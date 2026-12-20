#include "runtime_host.hpp"
#include "core/exit_intent.hpp"
#include "core/datapack.hpp"

#include "core/install_root.hpp"
#include "core/json_mini.hpp"
#include "core/log.hpp"
#include "core/pattern_scanner.hpp"
#include "core/startup_headroom.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <unordered_set>

namespace fc {

namespace {
#define FC_STR_IMPL(x) #x
#define FC_STR(x) FC_STR_IMPL(x)
#ifdef FC_RUNTIME_VERSION_RAW
constexpr const char* kRuntimeVersion = FC_STR(FC_RUNTIME_VERSION_RAW);
#else
constexpr const char* kRuntimeVersion = "0.3.0";
#endif

std::string fmt_vec3(const float v[3]) {
    char buf[96]{};
    std::snprintf(buf, sizeof(buf), "[%.4f,%.4f,%.4f]", v[0], v[1], v[2]);
    return std::string(buf);
}

std::string to_lower_ascii(std::string s) {
    for (char& c : s) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return s;
}

void build_pose_from_yaw_pitch(const float pos[3], float yaw_rad, float pitch_rad, float fov_deg, FcCameraPose& out) {
    out.struct_size = static_cast<uint32_t>(sizeof(FcCameraPose));
    out.abi_version = FC_SDK_ABI_VERSION;
    out.pos[0] = pos[0];
    out.pos[1] = pos[1];
    out.pos[2] = pos[2];

    const float cp = std::cos(pitch_rad);
    const float sp = std::sin(pitch_rad);
    const float sy = std::sin(yaw_rad);
    const float cy = std::cos(yaw_rad);

    out.forward[0] = cp * sy;
    out.forward[1] = sp;
    out.forward[2] = -cp * cy;

    // right = normalize(cross(forward, (0, 1, 0)))
    float rx = -out.forward[2];
    float ry = 0.0f;
    float rz = out.forward[0];
    const float rlen = std::sqrt(rx * rx + ry * ry + rz * rz);
    if (rlen > 1e-6f) {
        rx /= rlen;
        rz /= rlen;
    } else {
        rx = 1.0f;
        rz = 0.0f;
    }
    out.right[0] = rx;
    out.right[1] = ry;
    out.right[2] = rz;

    // up = cross(right, forward)
    out.up[0] = out.right[1] * out.forward[2] - out.right[2] * out.forward[1];
    out.up[1] = out.right[2] * out.forward[0] - out.right[0] * out.forward[2];
    out.up[2] = out.right[0] * out.forward[1] - out.right[1] * out.forward[0];

    out.fov_deg = fov_deg;
    out.valid = 1u;
}

/* C11 ABI Host Service Table trampolines */
void host_log_info(const char* mod_name, const char* message) {
    fc::log::info(mod_name && *mod_name ? mod_name : "mod", message ? message : "");
}

bool is_supported_abi_version(uint32_t ver) noexcept {
    return ver == FC_SDK_ABI_VERSION;
}

FcResult host_get_camera_pose(FcCameraPose* out_pose) {
    if (!out_pose) return FC_ERR_INVALID_ARG;
    if (out_pose->struct_size < sizeof(FcCameraPose)) return FC_ERR_BUFFER_TOO_SMALL;
    if (!is_supported_abi_version(out_pose->abi_version)) {
        return FC_ERR_ABI_MISMATCH;
    }
    return RuntimeHost::instance().camera_controller().get_current_camera_pose(*out_pose)
        ? FC_OK : FC_ERR_NOT_INITIALIZED;
}

FcResult host_set_camera_override(const FcCameraPose* pose) {
    if (!pose) return FC_ERR_INVALID_ARG;
    if (pose->struct_size < sizeof(FcCameraPose)) return FC_ERR_BUFFER_TOO_SMALL;
    if (!is_supported_abi_version(pose->abi_version)) {
        return FC_ERR_ABI_MISMATCH;
    }
    if (!RuntimeHost::instance().camera_controller().is_hooked()) {
        return FC_ERR_NOT_INITIALIZED;
    }
    return RuntimeHost::instance().camera_controller().set_camera_override(*pose)
        ? FC_OK : FC_ERR_INVALID_ARG;
}

FcResult host_clear_camera_override(void) {
    RuntimeHost::instance().camera_controller().clear_camera_override();
    return FC_OK;
}

FcResult host_set_input_suppressed(uint32_t suppressed) {
    if (!RuntimeHost::instance().camera_controller().is_hooked()) {
        return FC_ERR_NOT_INITIALIZED;
    }
    RuntimeHost::instance().camera_controller().set_input_suppressed(suppressed != 0);
    return FC_OK;
}

uint32_t host_is_camera_override_active(void) {
    return RuntimeHost::instance().camera_controller().is_override_active() ? 1u : 0u;
}

uint64_t host_register_frame_callback(FcFrameCallback fn, void* user_data) {
    auto& host = RuntimeHost::instance();
    auto owner = host.callback_owner(reinterpret_cast<const void*>(fn));
    core::CallbackOwner::Lease lease(owner);
    return lease ? host.camera_controller().register_frame_callback(fn, user_data, owner) : 0;
}

FcResult host_unregister_frame_callback(uint64_t callback_id) {
    return RuntimeHost::instance().camera_controller().unregister_frame_callback(callback_id)
        ? FC_OK : FC_ERR_NOT_FOUND;
}

FcResult host_get_local_player_pos(float out_pos[3]) {
    if (!out_pos) return FC_ERR_INVALID_ARG;
    return RuntimeHost::instance().get_local_player_pos_on_engine_thread(out_pos)
        ? FC_OK : FC_ERR_NOT_FOUND;
}

FcResult host_raycast(const float from[3], const float to[3], int32_t flags, FcRayCastHit* out_hit) {
    if (!from || !to || !out_hit) return FC_ERR_INVALID_ARG;
    if (out_hit->struct_size < sizeof(FcRayCastHit)) return FC_ERR_BUFFER_TOO_SMALL;
    if (!is_supported_abi_version(out_hit->abi_version)) {
        return FC_ERR_ABI_MISMATCH;
    }
    const auto rc = RuntimeHost::instance().world_service().raycast_on_engine_thread(from, to, flags);
    out_hit->struct_size = static_cast<uint32_t>(sizeof(FcRayCastHit));
    out_hit->abi_version = FC_SDK_ABI_VERSION;
    out_hit->ok = rc.ok ? 1u : 0u;
    out_hit->hit = rc.hit ? 1u : 0u;
    for (int i = 0; i < 3; ++i) {
        out_hit->hit_pos[i] = rc.hit_pos[i];
        out_hit->hit_normal[i] = rc.hit_normal[i];
    }
    out_hit->distance = rc.distance;
    return rc.ok ? FC_OK : FC_ERR_NOT_INITIALIZED;
}

void* host_get_game_window(void) {
    return static_cast<void*>(RuntimeHost::instance().camera_controller().get_game_window());
}

/* ---- C11 ABI v2 Startup Arbitration & Centralized Inline Hook Trampolines ---- */
FcResult host_claim_resource(
    const char*     mod_id,
    const char*     resource_key,
    uint32_t        access_mode,
    int32_t         priority,
    FcConflictInfo* out_conflict) {
    if (!mod_id || !*mod_id || !resource_key || !*resource_key) return FC_ERR_INVALID_ARG;
    return RuntimeHost::instance().resource_registry().claim_resource(
        mod_id, resource_key, access_mode, priority, out_conflict);
}

FcResult host_release_resource(const char* mod_id, const char* resource_key) {
    if (!mod_id || !*mod_id || !resource_key || !*resource_key) return FC_ERR_INVALID_ARG;
    return RuntimeHost::instance().resource_registry().release_resource(mod_id, resource_key);
}

FcResult host_hook_inline(
    const char*     mod_id,
    uint64_t        target_va,
    void*           detour_fn,
    void**          out_trampoline,
    const uint8_t*  expect_bytes,
    size_t          expect_len,
    uint32_t        access_mode,
    int32_t         priority,
    uint64_t*       out_hook_id,
    FcConflictInfo* out_conflict) {
    if (!mod_id || !*mod_id || target_va == 0 || !detour_fn || !out_trampoline) return FC_ERR_INVALID_ARG;
    return RuntimeHost::instance().install_mod_hook(
        mod_id, static_cast<uintptr_t>(target_va), detour_fn, out_trampoline,
        expect_bytes, expect_len, access_mode, priority, out_hook_id, out_conflict);
}

FcResult host_unhook_inline(uint64_t hook_id) {
    return RuntimeHost::instance().resource_registry().unhook_inline(hook_id);
}

uint32_t host_is_mod_enabled(const char* mod_id) {
    if (!mod_id || !*mod_id) return 0u;
    return RuntimeHost::instance().is_mod_enabled_query(mod_id) ? 1u : 0u;
}

uint32_t host_is_resource_claimed(const char* resource_key, char* out_owner_buf, size_t out_owner_cap) {
    if (!resource_key || !*resource_key) return 0u;
    std::string owner;
    const bool claimed = RuntimeHost::instance().resource_registry().is_resource_claimed(resource_key, owner);
    if (claimed && out_owner_buf && out_owner_cap > 0) {
        const size_t n = std::min(out_owner_cap - 1u, owner.size());
        std::memcpy(out_owner_buf, owner.data(), n);
        out_owner_buf[n] = '\0';
    }
    return claimed ? 1u : 0u;
}

FcResult host_set_mod_runtime_state(const char* mod_id, uint32_t state, const char* reason) {
    if (!mod_id || !*mod_id) return FC_ERR_INVALID_ARG;
    return RuntimeHost::instance().resource_registry().set_mod_runtime_state(
        mod_id, state, reason ? reason : "");
}

/* ---- C11 ABI v3 Generic Platform Primitives (IPC routing, ModAudit, RTTI/Settings, Engine Task) ---- */
FcResult host_register_ipc_handler(
    const char*      mod_id,
    const char*      method_name,
    FcModIpcCallback cb,
    void*            user_data) {
    if (!mod_id || !*mod_id || !method_name || !*method_name || !cb) {
        return FC_ERR_INVALID_ARG;
    }
    auto owner = RuntimeHost::instance().callback_owner(reinterpret_cast<const void*>(cb));
    core::CallbackOwner::Lease lease(owner);
    if (!lease) return FC_ERR_NOT_INITIALIZED;
    if (owner->id != to_lower_ascii(mod_id)) return FC_ERR_INVALID_ARG;
    const std::string method_copy(method_name);
    const bool ok = RuntimeHost::instance().ipc_server().register_mod_method(
        mod_id,
        method_copy,
        [cb, user_data, method_copy, owner](const std::string& params_json,
                                     std::string& out_result_json,
                                     std::string& out_error_msg) -> bool {
            core::CallbackOwner::Lease call(owner);
            if (!call) { out_error_msg = "Mod unavailable"; return false; }
            std::vector<char> buf(65536u, '\0');
            size_t out_len = 0;
            FcResult rc = cb(method_copy.c_str(), params_json.c_str(),
                             buf.data(), buf.size(), &out_len, user_data);
            if (rc == FC_ERR_BUFFER_TOO_SMALL && out_len > 0 && out_len < fc::ipc::kMaxMessageBytes) {
                buf.assign(out_len + 1u, '\0');
                out_len = 0;
                rc = cb(method_copy.c_str(), params_json.c_str(),
                        buf.data(), buf.size(), &out_len, user_data);
            }
            if (rc != FC_OK) {
                if (out_len > 0 && out_len <= buf.size()) {
                    out_error_msg.assign(buf.data(), out_len);
                } else {
                    out_error_msg = "mod IPC handler returned error " + std::to_string(static_cast<int>(rc));
                }
                return false;
            }
            if (out_len > 0 && out_len <= buf.size()) {
                out_result_json.assign(buf.data(), out_len);
            } else {
                out_result_json = "{}";
            }
            return true;
        });
    return ok ? FC_OK : FC_ERR_INVALID_ARG;
}

FcResult host_unregister_ipc_handler(const char* mod_id, const char* method_name) {
    if (!mod_id || !*mod_id || !method_name || !*method_name) {
        return FC_ERR_INVALID_ARG;
    }
    return RuntimeHost::instance().ipc_server().unregister_mod_method(mod_id, method_name)
        ? FC_OK : FC_ERR_NOT_FOUND;
}

FcResult host_get_loaded_mods_manifest(
    FcModAuditRecord* out_records,
    size_t            capacity,
    size_t            record_size,
    size_t*           out_count) {
    if (record_size != sizeof(FcModAuditRecord)) return FC_ERR_ABI_MISMATCH;
    return RuntimeHost::instance().get_loaded_mods_manifest_abi(out_records, capacity, out_count);
}

FcResult host_find_type_info(const char* type_name, FcTypeInfoView* out_view) {
    return RuntimeHost::instance().find_type_info_abi(type_name, out_view);
}

FcResult host_find_type_field(const char* type_name, const char* field_name, FcFieldInfoView* out_field) {
    return RuntimeHost::instance().find_type_field_abi(type_name, field_name, out_field);
}

FcResult host_get_settings_object(const char* settings_type_name, void** out_instance) {
    return RuntimeHost::instance().get_settings_object_abi(settings_type_name, out_instance);
}

FcResult host_enqueue_engine_task(
    FcEngineTaskCallback fn,
    void*                user_data,
    uint32_t             wait_for_completion,
    uint32_t             timeout_ms) {
    return RuntimeHost::instance().enqueue_engine_task_abi(fn, user_data, wait_for_completion, timeout_ms);
}

/* ---- C11 ABI v4 Render-Independent Tick, Externalized State & Declared Assets ---- */
uint64_t host_register_tick_callback(FcTickCallback fn, void* user_data) {
    return RuntimeHost::instance().register_tick_callback_abi(fn, user_data);
}

FcResult host_unregister_tick_callback(uint64_t callback_id) {
    return RuntimeHost::instance().unregister_tick_callback_abi(callback_id);
}

FcResult host_get_mod_data_dir(
    const char* mod_id,
    uint32_t    data_kind,
    char*       out_path_utf8,
    size_t      out_cap,
    size_t*     out_len) {
    return RuntimeHost::instance().get_mod_data_dir_abi(mod_id, data_kind, out_path_utf8, out_cap, out_len);
}

FcResult host_resolve_declared_asset_path(
    const char* mod_id,
    const char* asset_id,
    char*       out_path_utf8,
    size_t      out_cap,
    size_t*     out_len) {
    return RuntimeHost::instance().resolve_declared_asset_path_abi(mod_id, asset_id, out_path_utf8, out_cap, out_len);
}

FcResult host_refresh_mod_config_snapshot(const char* mod_id) {
    return RuntimeHost::instance().refresh_mod_config_snapshot_abi(mod_id);
}

int64_t query_qpc_now() {
    LARGE_INTEGER li{};
    QueryPerformanceCounter(&li);
    return li.QuadPart;
}

std::wstring get_env_wstr(const wchar_t* name) {
    wchar_t buf[1024]{};
    const DWORD n = GetEnvironmentVariableW(name, buf, static_cast<DWORD>(std::size(buf)));
    if (n == 0 || n >= std::size(buf)) return {};
    return std::wstring(buf, n);
}

void signal_named_event_if_set(const wchar_t* env_name) {
    const std::wstring ev_name = get_env_wstr(env_name);
    if (ev_name.empty()) return;
    HANDLE ev = OpenEventW(EVENT_MODIFY_STATE, FALSE, ev_name.c_str());
    if (ev) {
        SetEvent(ev);
        CloseHandle(ev);
    } else {
        fc::log::warn("runtime", "failed to open stage sync event", {
            {"event", fc::pe::wide_to_utf8(ev_name)},
            {"err", std::to_string(GetLastError())}
        });
    }
}

template <typename Fn>
bool run_on_engine_thread(
    fc::ipc::EngineCommandQueue& queue,
    Fn&&                         fn,
    uint32_t                     timeout_ms,
    bool                         bind_generation,
    decltype(fn())&              out_value,
    std::string&                 out_err) {
    auto start = std::make_shared<ipc::TaskStart>();
    auto fut = queue.enqueue(std::forward<Fn>(fn), timeout_ms, bind_generation, {}, start);
    if (fut.wait_for(std::chrono::milliseconds(timeout_ms)) != std::future_status::ready && start->claim()) {
        out_err = "Engine task timed out waiting for engine tick";
        return false;
    }
    auto outcome = fut.get();
    if (outcome.status != fc::ipc::EngineTaskStatus::Completed) {
        out_err = std::string("Engine task did not complete: ") +
                  fc::ipc::engine_task_status_to_string(outcome.status);
        return false;
    }
    out_value = std::move(outcome.value);
    return true;
}

} // namespace

RuntimeHost& RuntimeHost::instance() {
    // Controlled unload runs outside DllMain; process exit needs no worker teardown.
    static RuntimeHost* inst = new RuntimeHost();
    return *inst;
}

std::wstring RuntimeHost::resolve_runtime_dir() const {
    wchar_t path_buf[MAX_PATH * 4]{};
    const DWORD len = GetModuleFileNameW(self_module_, path_buf, static_cast<DWORD>(std::size(path_buf)));
    if (len > 0 && len < std::size(path_buf)) {
        std::filesystem::path p(std::wstring(path_buf, len));
        return p.parent_path().wstring();
    }
    return L".";
}

void RuntimeHost::on_dll_attach(HMODULE self_module) {
    self_module_ = self_module;
    DisableThreadLibraryCalls(self_module);

    // Never run heavy initialization inside DllMain loader lock.
    init_thread_ = CreateThread(nullptr, 0, &RuntimeHost::init_thread_proc, this, 0, nullptr);
}

DWORD WINAPI RuntimeHost::init_thread_proc(LPVOID param) {
    auto* self = static_cast<RuntimeHost*>(param);
    if (self) {
        self->initialize_worker();
    }
    return 0;
}

DWORD WINAPI RuntimeHost::unload_thread_proc(LPVOID param) {
    auto* self = static_cast<RuntimeHost*>(param);
    if (!self) return 0;

    // Brief yield so IPC response for "unload" flushes cleanly to client before stopping pipe.
    Sleep(50);
    if (self->init_thread_) {
        if (WaitForSingleObject(self->init_thread_, INFINITE) != WAIT_OBJECT_0) return 1;
        CloseHandle(self->init_thread_);
        self->init_thread_ = nullptr;
    }
    if (!self->shutdown_internal()) return 1;
    HMODULE mod = self->self_module_;
    if (mod) {
        FreeLibraryAndExitThread(mod, 0);
    }
    return 0;
}

void RuntimeHost::initialize_worker() {
    if (initialized_.exchange(true, std::memory_order_acq_rel)) {
        return;
    }

    runtime_dir_ = resolve_runtime_dir();
    const std::filesystem::path rt_path(runtime_dir_);
    const bool is_portable_bin = (_wcsicmp(rt_path.filename().c_str(), L"bin") == 0);
    const std::filesystem::path data_base = is_portable_bin ? rt_path.parent_path() : rt_path;

    const std::wstring inst_env = get_env_wstr(L"FC_INSTANCE_ID");
    instance_id_ = inst_env.empty()
        ? ("pid-" + std::to_string(GetCurrentProcessId()))
        : fc::pe::wide_to_utf8(inst_env);

    const std::wstring log_file_name = inst_env.empty()
        ? L"fc_runtime.log"
        : (L"fc_runtime_" + inst_env + L".log");
    const std::wstring log_path = (data_base / L"logs" / log_file_name).wstring();
    fc::log::Logger::instance().init(log_path, true, fc::log::Level::Debug);

    fc::log::info("runtime", "fc_runtime attached (Stage 0 Pre-Entry)", {
        {"version", kRuntimeVersion},
        {"instance_id", instance_id_},
        {"pid", std::to_string(GetCurrentProcessId())},
        {"dir", fc::pe::wide_to_utf8(runtime_dir_)}
    });

    // Stage 0 fast PE inspection (skip 208MB disk SHA-256 while host main thread is suspended;
    // fc_launcher verifies datapack SHA-256 pre-launch, and Stage 1 backfills full hash).
    fc::pe::ModuleFingerprint fp{};
    if (fc::pe::inspect_module(GetModuleHandleW(nullptr), fp, false)) {
        char stamp_hex[16]{};
        std::snprintf(stamp_hex, sizeof(stamp_hex), "0x%08X", fp.time_date_stamp);
        char base_hex[32]{};
        std::snprintf(base_hex, sizeof(base_hex), "0x%llX", static_cast<unsigned long long>(fp.image_base));
        fc::log::info("runtime", "host module header inspected", {
            {"module", fp.module_name},
            {"size", std::to_string(fp.file_size)},
            {"timestamp", stamp_hex},
            {"base", base_hex},
            {"sections", std::to_string(fp.sections.size())}
        });
        std::lock_guard<std::mutex> lk(state_mu_);
        host_fingerprint_ = std::move(fp);
        resource_registry_.set_host_image_bounds(host_fingerprint_.image_base, host_fingerprint_.size_of_image);
    }

    init_host_api();

    fc::pe::ModuleFingerprint fp_copy;
    {
        std::lock_guard<std::mutex> lk(state_mu_);
        fp_copy = host_fingerprint_;
    }

    const bool is_bf1_offline = get_env_wstr(L"FC_OFFLINE_MODE") == L"1";
    if (is_bf1_offline || !get_env_wstr(L"FC_STAGE0_READY_EVENT").empty()) {
        fc::datapack::Snapshot pack;
        std::string error;
        wchar_t exe[32768]{};
        const DWORD length = GetModuleFileNameW(nullptr, exe, static_cast<DWORD>(std::size(exe)));
        const auto requested_profile_raw = fc::pe::wide_to_utf8(get_env_wstr(L"FC_RUNTIME_PROFILE"));
        std::string requested_profile;
        requested_profile.reserve(requested_profile_raw.size());
        for (char c : requested_profile_raw) {
            requested_profile.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
        }
        if (!is_bf1_offline || !length || length >= std::size(exe) ||
            !fc::datapack::verify(rt_path, std::filesystem::path(exe).parent_path(), get_env_wstr(L"FC_GAME_ASSETS"),
                get_env_wstr(L"FC_DATAPACK_DEV") == L"1", pack, error, true) ||
            _wcsicmp(exe, pack.executable.c_str()) ||
            !fc::conflict::is_valid_runtime_profile(requested_profile) ||
            get_env_wstr(L"FC_HOST_PROFILE") != fc::pe::utf8_to_wide(pack.profile) ||
            get_env_wstr(L"FC_HOST_BUILD") != fc::pe::utf8_to_wide(pack.build) ||
            get_env_wstr(L"FC_DATAPACK_VERSION") != fc::pe::utf8_to_wide(pack.version)) {
            fc::log::error("runtime", "Stage 0 host identity rejected", {{"reason", error.empty() ? "process mismatch" : error}});
            return;
        }
        host_profile_ = pack.profile;
        host_build_ = pack.build;
        datapack_version_ = pack.version;
        runtime_profile_ = requested_profile;
    }

    // Optional deterministic fault-injection delay for Stage 0 timeout/recovery tests.
    const std::wstring delay_env = get_env_wstr(L"FC_STAGE0_TEST_DELAY_MS");
    if (!delay_env.empty()) {
        const long delay_ms = std::wcstol(delay_env.c_str(), nullptr, 10);
        if (delay_ms > 0 && delay_ms <= 60000) {
            fc::log::warn("runtime", "Stage 0 test delay active", {{"delay_ms", std::to_string(delay_ms)}});
            Sleep(static_cast<DWORD>(delay_ms));
            if (unload_requested_.load(std::memory_order_acquire)) return;
        }
    }

    // Stage 0: Start instance-isolated IPC pipe (FC_IPC_PIPE or default pipe) — fail closed on error.
    const std::wstring pipe_env = get_env_wstr(L"FC_IPC_PIPE");
    ipc_pipe_name_ = pipe_env.empty() ? std::wstring(fc::ipc::kDefaultPipeName) : pipe_env;
    register_ipc_methods();
    if (!ipc_server_.start(ipc_pipe_name_)) {
        fc::log::error("runtime", "Stage 0 IPC pipe start FAILED (failing closed; Stage0Ready NOT signaled)", {
            {"instance_id", instance_id_},
            {"pipe", fc::pe::wide_to_utf8(ipc_pipe_name_)}
        });
        return;
    }

    // Stage 0: White-box offline platform bootstrap (NativeLsxServer + OriginRegistryVirtualizer).
    if (is_bf1_offline) {
        std::string lsx_inst;
        const auto lsx_cfg = fc::bf1::lsx::OfflineBootstrap::load_config_from_env(lsx_inst);
        std::string stage0_err;
        if (!offline_bootstrap_.start_stage0(inline_hooks_, lsx_cfg, instance_id_, stage0_err, &fp_copy)) {
            fc::log::error("runtime", "Stage 0 offline bootstrap FAILED (failing closed; Stage0Ready NOT signaled)", {
                {"instance_id", instance_id_},
                {"error", stage0_err}
            });
            ipc_server_.stop();
            return;
        }
        if (runtime_profile_ == "server") {
            std::string ded_err;
            if (!dedicated_bootstrap_.start_stage0(fp_copy, inline_hooks_, ded_err)) {
                fc::log::error("runtime", "Stage 0 native dedicated bootstrap FAILED (failing closed; Stage0Ready NOT signaled)", {
                    {"instance_id", instance_id_},
                    {"error", ded_err}
                });
                offline_bootstrap_.shutdown(inline_hooks_);
                ipc_server_.stop();
                return;
            }
        }
    }

    fc::core::StartupHeadroom mod_headroom;
    if (is_bf1_offline && get_env_wstr(L"FC_STARTUP_HEADROOM") != L"0") {
        const bool reserved = mod_headroom.reserve(fp_copy.image_base);
        fc::log::info("runtime", "runtime mod address headroom", {{"reserved", reserved ? "true" : "false"}});
    }
    stage0_ready_qpc_.store(query_qpc_now(), std::memory_order_release);
    fc::log::info("runtime", "Stage 0 ready; signaling launcher barrier", {
        {"instance_id", instance_id_},
        {"pipe", fc::pe::wide_to_utf8(ipc_pipe_name_)},
        {"lsx_port", std::to_string(offline_bootstrap_.lsx_port())}
    });
    signal_named_event_if_set(L"FC_STAGE0_READY_EVENT");

    // Verify host code matches BF1 5161504 executable signature (single pass; no Denuvo unpack loop).
    // Fail closed for BF1 offline hosts; non-BF1 test hosts (e.g. fc_dummy_host) stop at Stage 0.
    bool host_code_verified = false;
    fc::scan::CompiledPattern host_probe{};
    if (fc::scan::parse_ida_pattern("48 8B 05 ? ? ? ? 48 85 C0 48 8D 48 08 75 03 49 8B CF E8", host_probe)) {
        host_code_verified = !fc::scan::scan_module_exec(fp_copy, host_probe).empty();
    }

    if (unload_requested_.load(std::memory_order_acquire)) {
        return;
    }

    if (!host_code_verified) {
        if (is_bf1_offline) {
            activation_failed_.store(true);
            fc::log::error("runtime", "BF1 host executable signature probe failed; blocking Stage 2 initialization (fail-closed)", {
                {"instance_id", instance_id_}
            });
        }
        return;
    }

    // Backfill full SHA-256 host fingerprint now that host main thread is running.
    {
        fc::pe::ModuleFingerprint full_fp{};
        if (fc::pe::inspect_module(GetModuleHandleW(nullptr), full_fp, true)) {
            std::lock_guard<std::mutex> lk(state_mu_);
            host_fingerprint_ = std::move(full_fp);
            fp_copy = host_fingerprint_;
        }
    }

    // Stage 2 (early): Load enabled "early" mods before Frostbite engine services initialize.
    struct ActivationGuard {
        RuntimeHost* host;
        ~ActivationGuard() {
            if (!host->mods_ready_qpc_.load() && !host->unload_requested_.load()) host->rollback_activation();
        }
    } activation{this};
    if (!load_manifest_mods_for_stage("early")) return;

    if (!world_service_.init(fp_copy)) {
        fc::log::error("runtime", "WorldService initialization failed; blocking EngineReady (fail-closed)", {
            {"instance_id", instance_id_}
        });
        return;
    }

    // ReflectionReady: wait until CRT static TypeInfo registration stabilizes (bf1_no_drm.exe 5161504).
    // Fail closed if TypeInfo catalog fails to stabilize or build.
    uintptr_t prev_head = 0;
    size_t prev_count = 0;
    int stable_hits = 0;
    bool rtti_stabilized = false;
    for (int attempt = 0; attempt < 150 && !unload_requested_.load(std::memory_order_acquire); ++attempt) {
        uintptr_t ptr_va = 0, head_va = 0;
        size_t cur_count = 0;
        if (fc::bf1::rtti::probe_typeinfo_list_state(fp_copy, ptr_va, head_va, cur_count)) {
            if (head_va != 0 && cur_count >= 4096 && head_va == prev_head && cur_count == prev_count) {
                ++stable_hits;
                if (stable_hits >= 2) {
                    rtti_stabilized = true;
                    break;
                }
            } else {
                prev_head = head_va;
                prev_count = cur_count;
                stable_hits = 0;
            }
        }
        Sleep(100);
    }

    if (unload_requested_.load(std::memory_order_acquire)) {
        return;
    }

    if (!rtti_stabilized || !ensure_rtti_catalog(true)) {
        fc::log::error("runtime", "ReflectionReady failed (TypeInfo did not stabilize); blocking EngineReady (fail-closed)", {
            {"instance_id", instance_id_},
            {"last_count", std::to_string(prev_count)}
        });
        return;
    }

    size_t rtti_n = 0;
    {
        std::lock_guard<std::mutex> lk(state_mu_);
        rtti_n = rtti_catalog_.types.size();
    }
    if (rtti_n < 4096) {
        fc::log::error("runtime", "ReflectionReady rejected incomplete TypeInfo catalog (fail-closed)", {
            {"instance_id", instance_id_},
            {"rtti_type_count", std::to_string(rtti_n)}
        });
        return;
    }

    reflection_ready_qpc_.store(query_qpc_now(), std::memory_order_release);
    fc::log::info("runtime", "ReflectionReady (TypeInfo catalog stabilized)", {
        {"instance_id", instance_id_},
        {"rtti_type_count", std::to_string(rtti_n)}
    });

    settings_service_.init(fp_copy);
    world_composer_.init(fp_copy, &world_service_);
    asset_composer_.init(fp_copy, &world_service_);

    // EngineReady: install non-render GameLoop tick pump and wait for first verified engine tick.
    // Completely decoupled from GameRenderer / CameraController availability.
    const bool tick_installed = engine_tick_pump_.init(
        fp_copy, &inline_hooks_, &world_service_, &ipc_server_.engine_queue());
    bool engine_ready = false;
    if (tick_installed) {
        for (int attempt = 0; attempt < 300 && !unload_requested_.load(std::memory_order_acquire); ++attempt) {
            if (engine_tick_pump_.tick_count() > 0) {
                engine_ready = true;
                break;
            }
            Sleep(100);
        }
    }

    if (!engine_ready || unload_requested_.load(std::memory_order_acquire)) {
        if (!unload_requested_.load(std::memory_order_acquire)) {
            fc::log::error("runtime", "EngineReady timed out waiting for verified GameLoop tick (fail-closed)", {
                {"instance_id", instance_id_},
                {"tick_installed", tick_installed ? "true" : "false"}
            });
        }
        return;
    }

    uintptr_t current_ptr = 0, current_head = 0;
    size_t current_count = 0;
    if (!bf1::rtti::probe_typeinfo_list_state(fp_copy, current_ptr, current_head, current_count) ||
        current_count < 4096 || ((current_head != prev_head || current_count != prev_count) && !ensure_rtti_catalog(true))) {
        fc::log::error("runtime", "TypeInfo verification failed at first tick");
        return;
    }
    if (runtime_profile_ == "server" && !dedicated_bootstrap_.initialized()) {
        fc::log::error("runtime", "Dedicated init not verified at first engine tick");
        rollback_activation();
        engine_tick_pump_.request_host_exit();
        return;
    }
    engine_ready_qpc_.store(query_qpc_now(), std::memory_order_release);
    const auto tick_st = engine_tick_pump_.get_status();
    fc::log::info("runtime", "EngineReady (non-render GameLoop tick pump verified)", {
        {"instance_id", instance_id_},
        {"tick_source", tick_st.tick_source},
        {"tick_tid", std::to_string(tick_st.thread_id)},
        {"tick_count", std::to_string(tick_st.tick_count)}
    });

    // WorldComposer & AssetComposer level checks run on engine logic tick:
    // triggered immediately on level transitions or every 1000ms (no render frame counting).
    last_composer_check_ms_.store(0, std::memory_order_release);
    composer_tick_cb_id_ = engine_tick_pump_.register_tick_callback(
        [](float /*dt*/, bool level_changed, void* ud) {
            auto* self = static_cast<RuntimeHost*>(ud);
            if (!self) return;
            const uint64_t now_ms = GetTickCount64();
            const uint64_t prev_ms = self->last_composer_check_ms_.load(std::memory_order_acquire);
            if (!level_changed && prev_ms != 0 && (now_ms - prev_ms) < 1000u) {
                return;
            }
            self->last_composer_check_ms_.store(now_ms, std::memory_order_release);

            if (level_changed) self->asset_composer_.invalidate_scene_on_engine_thread();
            std::unique_lock lock(self->state_mu_, std::try_to_lock);
            const bool ready = lock.owns_lock() && self->mods_ready_qpc_.load() && !self->shutting_down_.load();
            self->world_composer_.on_level_check_engine_thread(ready ? &self->rtti_catalog_ : nullptr,
                                                                level_changed, now_ms);
        },
        this);

    {
        if (unload_requested_.load() || !load_manifest_rules_if_present()) return;
        if (mod_headroom.base()) {
            const bool released = mod_headroom.release();
            fc::log::info("runtime", "runtime mod address headroom", {{"released", released ? "true" : "false"}});
        }
        if (!load_manifest_mods_for_stage("runtime") || unload_requested_.load()) return;
        mods_ready_qpc_.store(query_qpc_now(), std::memory_order_release);
        fc::log::info("runtime", "ModsReady (engine and runtime mods initialized without render dependency)", {
            {"instance_id", instance_id_}
        });
    }

    // Optional RenderReady branch: skipped in server profile (native Dedicated instance).
    if (runtime_profile_ == "server") {
        fc::log::info("runtime", "RenderReady skipped in server runtime profile", {
            {"instance_id", instance_id_},
            {"runtime_profile", runtime_profile_}
        });
        return;
    }

    // Attach CameraController when GameRenderer becomes available in standard profile.
    for (int attempt = 0; attempt < 240 && !unload_requested_.load(std::memory_order_acquire); ++attempt) {
        if (world_service_.get_game_renderer() != 0 &&
            camera_controller_.init(fp_copy, &world_service_, &inline_hooks_)) {
            render_ready_qpc_.store(query_qpc_now(), std::memory_order_release);
            const auto cam_st = camera_controller_.get_status();
            fc::log::info("runtime", "RenderReady (optional CameraController attached)", {
                {"instance_id", instance_id_},
                {"render_hook", cam_st.render_hooked ? "true" : "false"},
                {"world_view_hook", cam_st.world_view_hooked ? "true" : "false"}
            });
            break;
        }
        Sleep(250);
    }
}

void RuntimeHost::rollback_activation() {
    activation_failed_.store(true, std::memory_order_release);
    fc::log::error("runtime", "Activation failed; rolling back loaded mods and rules");
    world_composer_.clear_rules();
    asset_composer_.clear_rules();
    for (;;) {
        std::string name;
        {
            std::lock_guard lock(mods_mu_);
            if (loaded_mods_.empty()) break;
            name = loaded_mods_.back().name;
        }
        std::string err;
        if (!unload_mod(name, err)) {
            fc::log::error("runtime", "Rollback incomplete; module retained", {{"error", err}});
            break;
        }
    }
}

std::string RuntimeHost::current_lifecycle_stage() const {
    if (activation_failed_.load(std::memory_order_acquire) || dedicated_bootstrap_.failed()) return "activation_failed";
    if (mods_ready_qpc_.load(std::memory_order_acquire) != 0) return "mods_ready";
    if (engine_ready_qpc_.load(std::memory_order_acquire) != 0) return "engine_ready";
    if (reflection_ready_qpc_.load(std::memory_order_acquire) != 0) return "reflection_ready";
    if (stage0_ready_qpc_.load(std::memory_order_acquire) != 0) return "platform_ready";
    return "initializing";
}

bool RuntimeHost::ensure_rtti_catalog(bool force_refresh) {
    fc::pe::ModuleFingerprint fp_copy;
    size_t existing_count = 0;
    uintptr_t existing_head = 0;
    {
        std::lock_guard<std::mutex> lk(state_mu_);
        existing_count = rtti_catalog_.types.size();
        existing_head = rtti_catalog_.discovery.first_type_info_va;
        if (!force_refresh && existing_count >= 4096) return true;
        fp_copy = host_fingerprint_;
    }
    if (!force_refresh && existing_count > 0) {
        uintptr_t ptr_va = 0, head_va = 0;
        size_t cur_count = 0;
        if (fc::bf1::rtti::probe_typeinfo_list_state(fp_copy, ptr_va, head_va, cur_count) &&
            head_va == existing_head && cur_count <= existing_count) {
            return true;
        }
    }
    fc::bf1::rtti::TypeInfoCatalog cat;
    if (!fc::bf1::rtti::discover_and_build_catalog(fp_copy, cat)) {
        return !force_refresh && existing_count > 0;
    }
    std::lock_guard<std::mutex> lk(state_mu_);
    rtti_probed_ = true;
    if (cat.types.size() >= rtti_catalog_.types.size()) {
        rtti_catalog_ = std::move(cat);
    }
    return !rtti_catalog_.types.empty();
}

bool RuntimeHost::get_local_player_pos_on_engine_thread(float out_pos[3]) {
    std::unique_lock<std::mutex> lk(state_mu_, std::try_to_lock);
    if (!lk.owns_lock() || rtti_catalog_.types.empty()) {
        return false;
    }
    return world_service_.get_local_soldier_pos_on_engine_thread(rtti_catalog_, out_pos);
}

void RuntimeHost::init_host_api() {
    host_api_.struct_size = static_cast<uint32_t>(sizeof(FcHostApi));
    host_api_.abi_version = FC_SDK_ABI_VERSION;
    host_api_.log_info = &host_log_info;
    host_api_.get_camera_pose = &host_get_camera_pose;
    host_api_.set_camera_override = &host_set_camera_override;
    host_api_.clear_camera_override = &host_clear_camera_override;
    host_api_.set_input_suppressed = &host_set_input_suppressed;
    host_api_.is_camera_override_active = &host_is_camera_override_active;
    host_api_.register_frame_callback = &host_register_frame_callback;
    host_api_.unregister_frame_callback = &host_unregister_frame_callback;
    host_api_.get_local_player_pos = &host_get_local_player_pos;
    host_api_.raycast = &host_raycast;
    host_api_.get_game_window = &host_get_game_window;

    // ABI v2 startup arbitration & centralized inline hook APIs
    host_api_.claim_resource = &host_claim_resource;
    host_api_.release_resource = &host_release_resource;
    host_api_.hook_inline = &host_hook_inline;
    host_api_.unhook_inline = &host_unhook_inline;
    host_api_.is_mod_enabled = &host_is_mod_enabled;
    host_api_.is_resource_claimed = &host_is_resource_claimed;
    host_api_.set_mod_runtime_state = &host_set_mod_runtime_state;

    // ABI v3 generic platform primitives
    host_api_.register_ipc_handler = &host_register_ipc_handler;
    host_api_.unregister_ipc_handler = &host_unregister_ipc_handler;
    host_api_.get_loaded_mods_manifest = &host_get_loaded_mods_manifest;
    host_api_.find_type_info = &host_find_type_info;
    host_api_.find_type_field = &host_find_type_field;
    host_api_.get_settings_object = &host_get_settings_object;
    host_api_.enqueue_engine_task = &host_enqueue_engine_task;

    // ABI v4 render-independent tick, externalized state & declared assets
    host_api_.register_tick_callback = &host_register_tick_callback;
    host_api_.unregister_tick_callback = &host_unregister_tick_callback;
    host_api_.get_mod_data_dir = &host_get_mod_data_dir;
    host_api_.resolve_declared_asset_path = &host_resolve_declared_asset_path;
    host_api_.refresh_mod_config_snapshot = &host_refresh_mod_config_snapshot;
}

FcResult RuntimeHost::get_loaded_mods_manifest_abi(
    FcModAuditRecord* out_records,
    size_t            capacity,
    size_t*           out_count) {
    if (!out_count) return FC_ERR_INVALID_ARG;
    const auto snap = build_merged_diagnostics_snapshot();

    std::vector<FcModAuditRecord> records;
    {
        std::lock_guard<std::mutex> lk(mods_mu_);
        for (const auto& m : snap.mods) {
            if (m.state == fc::conflict::LifecycleState::Disabled) continue;
            FcModAuditRecord rec{};
            rec.struct_size = static_cast<uint32_t>(sizeof(FcModAuditRecord));
            rec.abi_version = FC_SDK_ABI_VERSION;
            std::snprintf(rec.mod_id, sizeof(rec.mod_id), "%s", m.id.c_str());
            std::snprintf(rec.version, sizeof(rec.version), "%s", m.version.c_str());
            rec.network_tier = static_cast<uint32_t>(m.network_tier);
            switch (m.state) {
                case fc::conflict::LifecycleState::Active:           rec.runtime_state = FC_MOD_STATE_ACTIVE; break;
                case fc::conflict::LifecycleState::Partial:          rec.runtime_state = FC_MOD_STATE_PARTIAL; break;
                case fc::conflict::LifecycleState::Yielded:          rec.runtime_state = FC_MOD_STATE_YIELDED; break;
                case fc::conflict::LifecycleState::ConflictBlocked:  rec.runtime_state = FC_MOD_STATE_CONFLICT_BLOCKED; break;
                case fc::conflict::LifecycleState::OutdatedMod:      rec.runtime_state = FC_MOD_STATE_OUTDATED; break;
                case fc::conflict::LifecycleState::AuditBlocked:     rec.runtime_state = FC_MOD_STATE_AUDIT_BLOCKED; break;
                case fc::conflict::LifecycleState::IncompatibleHost: rec.runtime_state = FC_MOD_STATE_INCOMPATIBLE_HOST; break;
                case fc::conflict::LifecycleState::ProfileSkipped:   rec.runtime_state = FC_MOD_STATE_PROFILE_SKIPPED; break;
                case fc::conflict::LifecycleState::AssetMissing:     rec.runtime_state = FC_MOD_STATE_ASSET_MISSING; break;
                default:                                             rec.runtime_state = FC_MOD_STATE_FAILED; break;
            }
            const auto fit = manifest_fingerprints_.find(to_lower_ascii(m.id));
            if (fit != manifest_fingerprints_.end() && fit->second.ok) {
                std::memcpy(rec.package_sha256, fit->second.package_sha256, 32);
                rec.has_gameplay_config = fit->second.has_gameplay_config ? 1u : 0u;
                std::memcpy(rec.gameplay_config_sha256, fit->second.gameplay_config_sha256, 32);
                rec.has_shared_assets = fit->second.has_shared_assets ? 1u : 0u;
                std::memcpy(rec.shared_assets_sha256, fit->second.shared_assets_sha256, 32);
            }
            records.push_back(rec);
        }
    }

    *out_count = records.size();
    if (!out_records) {
        return FC_OK;
    }
    if (capacity < records.size()) {
        return FC_ERR_BUFFER_TOO_SMALL;
    }
    for (size_t i = 0; i < records.size(); ++i) {
        out_records[i] = records[i];
    }
    return FC_OK;
}

FcResult RuntimeHost::find_type_info_abi(const char* type_name, FcTypeInfoView* out_view) {
    if (!type_name || !*type_name || !out_view) return FC_ERR_INVALID_ARG;
    if (out_view->struct_size < sizeof(FcTypeInfoView)) return FC_ERR_BUFFER_TOO_SMALL;
    if (!is_supported_abi_version(out_view->abi_version)) return FC_ERR_ABI_MISMATCH;

    if (!ensure_rtti_catalog()) return FC_ERR_NOT_INITIALIZED;
    std::lock_guard<std::mutex> lk(state_mu_);
    const auto* te = rtti_catalog_.find_by_name(type_name);
    if (!te) return FC_ERR_NOT_FOUND;

    out_view->struct_size = static_cast<uint32_t>(sizeof(FcTypeInfoView));
    out_view->abi_version = FC_SDK_ABI_VERSION;
    out_view->type_info_va = te->type_info_va;
    out_view->info_data_va = te->info_data_va;
    out_view->super_va = te->super_va;
    out_view->default_instance_va = te->default_instance_va;
    out_view->total_size = te->total_size;
    out_view->class_id = te->class_id;
    out_view->field_count = static_cast<uint32_t>(te->fields.size());
    out_view->is_class = te->is_class ? 1u : 0u;
    std::snprintf(out_view->name, sizeof(out_view->name), "%s", te->name.c_str());
    std::snprintf(out_view->super_name, sizeof(out_view->super_name), "%s", te->super_name.c_str());
    return FC_OK;
}

FcResult RuntimeHost::find_type_field_abi(const char* type_name, const char* field_name, FcFieldInfoView* out_field) {
    if (!type_name || !*type_name || !field_name || !*field_name || !out_field) return FC_ERR_INVALID_ARG;
    if (out_field->struct_size < sizeof(FcFieldInfoView)) return FC_ERR_BUFFER_TOO_SMALL;
    if (!is_supported_abi_version(out_field->abi_version)) return FC_ERR_ABI_MISMATCH;

    if (!ensure_rtti_catalog()) return FC_ERR_NOT_INITIALIZED;
    std::lock_guard<std::mutex> lk(state_mu_);
    const auto* cur = rtti_catalog_.find_by_name(type_name);
    if (!cur) return FC_ERR_NOT_FOUND;

    std::unordered_set<uintptr_t> seen;
    while (cur && seen.insert(cur->type_info_va).second) {
        for (const auto& f : cur->fields) {
            if (f.name == field_name) {
                out_field->struct_size = static_cast<uint32_t>(sizeof(FcFieldInfoView));
                out_field->abi_version = FC_SDK_ABI_VERSION;
                out_field->offset = f.offset;
                out_field->flags = f.flags;
                out_field->field_type_va = f.field_type_va;
                std::snprintf(out_field->name, sizeof(out_field->name), "%s", f.name.c_str());
                std::snprintf(out_field->field_type_name, sizeof(out_field->field_type_name), "%s", f.field_type_name.c_str());
                return FC_OK;
            }
        }
        cur = cur->super_name.empty() ? nullptr : rtti_catalog_.find_by_name(cur->super_name);
    }
    return FC_ERR_NOT_FOUND;
}

FcResult RuntimeHost::get_settings_object_abi(const char* settings_type_name, void** out_instance) {
    if (!settings_type_name || !*settings_type_name || !out_instance) return FC_ERR_INVALID_ARG;
    *out_instance = nullptr;
    if (!settings_service_.is_ready() || !ensure_rtti_catalog()) return FC_ERR_NOT_INITIALIZED;

    std::lock_guard<std::mutex> lk(state_mu_);
    fc::bf1::settings::SettingsInstanceEntry entry{};
    if (!settings_service_.find_settings(rtti_catalog_, settings_type_name, entry)) {
        return FC_ERR_NOT_FOUND;
    }
    *out_instance = reinterpret_cast<void*>(entry.instance_va);
    return FC_OK;
}

std::shared_ptr<core::CallbackOwner> RuntimeHost::callback_owner(const void* fn) {
    if (!fn || unload_requested_.load(std::memory_order_acquire)) return {};
    MEMORY_BASIC_INFORMATION mem{};
    if (!VirtualQuery(fn, &mem, sizeof(mem)) || mem.Type != MEM_IMAGE) return {};
    std::lock_guard lock(mods_mu_);
    auto it = owners_.find(static_cast<HMODULE>(mem.AllocationBase));
    return it == owners_.end() ? nullptr : it->second;
}

FcResult RuntimeHost::install_mod_hook(const char* mod_id, uintptr_t target, void* detour, void** trampoline,
                                       const uint8_t* expected, size_t length, uint32_t mode, int32_t priority,
                                       uint64_t* hook_id, FcConflictInfo* conflict) {
    std::lock_guard guard(hook_admission_mu_);
    auto owner = callback_owner(detour);
    core::CallbackOwner::Lease lease(owner);
    if (!lease || owner->id != to_lower_ascii(mod_id)) return FC_ERR_INVALID_ARG;
    const auto rc = resource_registry_.hook_inline(mod_id, target, detour, trampoline, expected, length,
                                                   mode, priority, hook_id, conflict);
    // A raw detour has no generic return boundary; keep its code and dependencies mapped until exit.
    if (rc == FC_OK) raw_mod_code_published_.store(true);
    return rc;
}

void RuntimeHost::retire_callbacks(HMODULE module, const std::shared_ptr<core::CallbackOwner>& owner) {
    owner->close();
    {
        std::lock_guard lock(mods_mu_);
        owners_.erase(module);
    }
    ipc_server_.engine_queue().cancel_owner(owner);
    owner->wait_idle();
    // A producer admitted just before close may have finished enqueueing during the wait.
    ipc_server_.engine_queue().cancel_owner(owner);
    engine_tick_pump_.remove_owner(owner);
    camera_controller_.remove_owner(owner);
}

uint64_t RuntimeHost::register_tick_callback_abi(FcTickCallback fn, void* user_data) {
    if (!fn) return 0;
    auto owner = callback_owner(reinterpret_cast<const void*>(fn));
    core::CallbackOwner::Lease lease(owner);
    if (!lease) return 0;
    return engine_tick_pump_.register_abi_tick_callback(fn, user_data, owner);
}

FcResult RuntimeHost::unregister_tick_callback_abi(uint64_t callback_id) {
    if (callback_id == 0) return FC_ERR_INVALID_ARG;
    return engine_tick_pump_.unregister_tick_callback(callback_id) ? FC_OK : FC_ERR_NOT_FOUND;
}

FcResult RuntimeHost::get_mod_data_dir_abi(
    const char* mod_id,
    uint32_t    data_kind,
    char*       out_path_utf8,
    size_t      out_cap,
    size_t*     out_len) {
    if (!mod_id || !*mod_id) return FC_ERR_INVALID_ARG;
    if (data_kind > static_cast<uint32_t>(fc::state::ModDataKind::Workspace)) return FC_ERR_INVALID_ARG;

    std::filesystem::path root;
    std::string inst;
    {
        std::lock_guard<std::mutex> lk(mods_mu_);
        root = moddata_root_;
    }
    {
        std::lock_guard<std::mutex> lk(state_mu_);
        inst = instance_id_.empty() ? "default" : instance_id_;
    }
    std::string err;
    if (root.empty() && !fc::state::default_moddata_root(root, err)) {
        return FC_ERR_IO;
    }

    std::filesystem::path target_dir;
    if (!fc::state::resolve_mod_data_dir(
            root, mod_id, static_cast<fc::state::ModDataKind>(data_kind), inst, target_dir, err, true)) {
        fc::log::warn("modhost", "failed resolving externalized mod data directory", {
            {"mod_id", mod_id},
            {"error", err}
        });
        return FC_ERR_IO;
    }

    const std::string utf8 = fc::pe::wide_to_utf8(target_dir.wstring());
    if (out_len) *out_len = utf8.size();
    if (!out_path_utf8) return FC_OK;
    if (out_cap <= utf8.size()) return FC_ERR_BUFFER_TOO_SMALL;
    std::memcpy(out_path_utf8, utf8.data(), utf8.size());
    out_path_utf8[utf8.size()] = '\0';
    return FC_OK;
}

FcResult RuntimeHost::resolve_declared_asset_path_abi(
    const char* mod_id,
    const char* asset_id,
    char*       out_path_utf8,
    size_t      out_cap,
    size_t*     out_len) {
    if (!mod_id || !*mod_id || !asset_id || !*asset_id) return FC_ERR_INVALID_ARG;
    ensure_mod_resolution_plan();

    const std::string mod_key = to_lower_ascii(mod_id);
    const std::string asset_key = to_lower_ascii(asset_id);
    std::lock_guard<std::mutex> asset_lock(asset_mu_);
    const std::string cache_key = mod_key + "|" + asset_key;
    fc::assets::ExternalAssetDeclaration decl{};
    bool found_decl = false;
    std::filesystem::path assets_root;
    std::filesystem::path data_root;
    std::string active_host_build;
    {
        std::lock_guard<std::mutex> lk(mods_mu_);
        auto cit = verified_asset_paths_.find(cache_key);
        if (cit != verified_asset_paths_.end()) {
            const std::string& cached = cit->second;
            if (out_len) *out_len = cached.size();
            if (!out_path_utf8) return FC_OK;
            if (out_cap <= cached.size()) return FC_ERR_BUFFER_TOO_SMALL;
            std::memcpy(out_path_utf8, cached.data(), cached.size());
            out_path_utf8[cached.size()] = '\0';
            return FC_OK;
        }
        assets_root = shared_assets_root_;
        data_root = moddata_root_;
        auto it = manifest_records_.find(mod_key);
        if (it != manifest_records_.end()) {
            for (const auto& ea : it->second.external_assets) {
                if (to_lower_ascii(ea.asset_id) == asset_key) {
                    decl = ea;
                    found_decl = true;
                    break;
                }
            }
        }
    }
    {
        std::lock_guard<std::mutex> lk(state_mu_);
        active_host_build = host_build_.empty() ? fc::conflict::kDefaultHostBuild : host_build_;
    }
    if (!found_decl || !asset_read_lease_.active()) {
        return FC_ERR_NOT_FOUND;
    }
    std::string err;
    if (assets_root.empty() && !fc::assets::default_shared_assets_root(assets_root, err)) {
        return FC_ERR_IO;
    }
    if (data_root.empty()) {
        std::string derr;
        fc::state::default_moddata_root(data_root, derr);
    }
    const std::filesystem::path verify_cache = data_root.empty()
        ? std::filesystem::path{}
        : fc::state::default_verification_cache_root(data_root);

    fc::assets::VerifyAssetOptions verify{decl.size, active_host_build, false, verify_cache};
    verify.lease = &asset_read_lease_;
    const auto vr = fc::assets::verify_installed_asset(assets_root, decl.asset_id, decl.sha256, verify);
    if (vr.status == fc::assets::AssetVerifyStatus::Missing) {
        return FC_ERR_NOT_FOUND;
    }
    if (vr.status != fc::assets::AssetVerifyStatus::Ok) {
        fc::log::warn("modhost", "declared external asset verification failed", {
            {"mod_id", mod_id},
            {"asset_id", asset_id},
            {"error", vr.error}
        });
        return FC_ERR_INTEGRITY;
    }

    const std::string utf8 = fc::pe::wide_to_utf8(vr.payload_path.wstring());
    {
        std::lock_guard<std::mutex> lk(mods_mu_);
        verified_asset_paths_[cache_key] = utf8;
    }
    if (out_len) *out_len = utf8.size();
    if (!out_path_utf8) return FC_OK;
    if (out_cap <= utf8.size()) return FC_ERR_BUFFER_TOO_SMALL;
    std::memcpy(out_path_utf8, utf8.data(), utf8.size());
    out_path_utf8[utf8.size()] = '\0';
    return FC_OK;
}

FcResult RuntimeHost::refresh_mod_config_snapshot_abi(const char* mod_id) {
    if (!mod_id || !*mod_id) return FC_ERR_INVALID_ARG;
    ensure_mod_resolution_plan();

    std::lock_guard refresh(config_refresh_mu_);
    const std::string mod_key = to_lower_ascii(mod_id);
    fc::conflict::ModManifest manifest{};
    std::wstring mod_dir;
    std::filesystem::path data_root;
    {
        std::lock_guard<std::mutex> lk(mods_mu_);
        auto mit = manifest_records_.find(mod_key);
        auto dit = manifest_dirs_.find(mod_key);
        if (mit == manifest_records_.end() || dit == manifest_dirs_.end()) {
            return FC_ERR_NOT_FOUND;
        }
        manifest = mit->second;
        mod_dir = dit->second;
        data_root = moddata_root_;
    }

    std::string err;
    if (data_root.empty() && !fc::state::default_moddata_root(data_root, err)) {
        return FC_ERR_IO;
    }

    if (!manifest.network.sync_config) return FC_OK;
    fc::audit::ModFingerprintResult updated;
    if (!fc::state::compute_effective_gameplay_config_hash(mod_dir, data_root, mod_key, manifest.config_file,
            manifest.network.sync_fields, updated.has_gameplay_config, updated.gameplay_config_sha256,
            updated.gameplay_config_sha256_hex, err)) return FC_ERR_IO;

    std::lock_guard lock(mods_mu_);
    auto it = manifest_fingerprints_.find(mod_key);
    if (it == manifest_fingerprints_.end()) return FC_ERR_NOT_FOUND;
    auto& fp = it->second;
    fp.has_gameplay_config = updated.has_gameplay_config;
    fp.gameplay_config_sha256_hex = updated.gameplay_config_sha256_hex;
    std::memcpy(fp.gameplay_config_sha256, updated.gameplay_config_sha256, 32);
    for (auto& st : mod_resolution_.mods) {
        if (to_lower_ascii(st.id) != mod_key) continue;
        st.has_gameplay_config = fp.has_gameplay_config;
        st.gameplay_config_sha256 = fp.gameplay_config_sha256_hex;
        break;
    }
    return FC_OK;
}

FcResult RuntimeHost::enqueue_engine_task_abi(
    FcEngineTaskCallback fn,
    void*                user_data,
    uint32_t             wait_for_completion,
    uint32_t             timeout_ms) {
    if (!fn) return FC_ERR_INVALID_ARG;
    if (!engine_tick_pump_.is_active()) return FC_ERR_NOT_INITIALIZED;
    if (wait_for_completion && engine_tick_pump_.on_tick_thread()) return FC_ERR_BUSY;
    auto owner = callback_owner(reinterpret_cast<const void*>(fn));
    core::CallbackOwner::Lease lease(owner);
    if (!lease) return FC_ERR_NOT_INITIALIZED;
    auto start = wait_for_completion ? std::make_shared<ipc::TaskStart>() : nullptr;
    const uint32_t wait_ms = (timeout_ms == 0) ? 3000u : timeout_ms;
    auto fut = ipc_server_.engine_queue().enqueue(
        [fn, user_data]() {
            fn(user_data);
            return true;
        },
        wait_ms, true, owner, start);
    if (wait_for_completion || fut.wait_for(std::chrono::milliseconds(0)) == std::future_status::ready) {
        if (wait_for_completion && fut.wait_for(std::chrono::milliseconds(wait_ms)) != std::future_status::ready && start->claim()) {
            return FC_ERR_BUSY;
        }
        const auto outcome = fut.get();
        switch (outcome.status) {
            case fc::ipc::EngineTaskStatus::Completed:   return FC_OK;
            case fc::ipc::EngineTaskStatus::Failed:      return FC_ERR_INTERNAL;
            case fc::ipc::EngineTaskStatus::TimedOut:
            case fc::ipc::EngineTaskStatus::QueueFull:   return FC_ERR_BUSY;
            case fc::ipc::EngineTaskStatus::Invalidated:
            case fc::ipc::EngineTaskStatus::QueueClosed:
            case fc::ipc::EngineTaskStatus::NotReady:
            default:                                     return FC_ERR_NOT_INITIALIZED;
        }
    }
    return FC_OK;
}

bool RuntimeHost::is_mod_enabled_query(const std::string& mod_id) {
    ensure_mod_resolution_plan();
    const std::string needle = to_lower_ascii(mod_id);
    std::lock_guard<std::mutex> lk(mods_mu_);
    for (const auto& m : mod_resolution_.mods) {
        if (to_lower_ascii(m.id) == needle) {
            return m.state == fc::conflict::LifecycleState::Active ||
                   m.state == fc::conflict::LifecycleState::Partial;
        }
    }
    return false;
}

bool RuntimeHost::load_mod(
    const std::wstring& path,
    std::string&        out_name,
    std::string&        out_err,
    const std::string&  manifest_mod_id,
    FcResult*           out_init_rc) {
    if (out_init_rc) *out_init_rc = FC_OK;
    if (path.empty()) {
        out_err = "Empty mod DLL path";
        return false;
    }

    std::error_code ec;
    std::filesystem::path p = std::filesystem::weakly_canonical(std::filesystem::path(path), ec);
    if (ec) {
        p = std::filesystem::path(path);
    }
    if (!std::filesystem::exists(p, ec)) {
        out_err = "Mod DLL not found: " + fc::pe::wide_to_utf8(p.wstring());
        return false;
    }

    const std::string mod_name = fc::pe::wide_to_utf8(p.filename().wstring());
    const std::string mod_name_low = to_lower_ascii(mod_name);
    const std::string& effective_id = manifest_mod_id;

    {
        std::lock_guard<std::mutex> lk(mods_mu_);
        for (const auto& m : loaded_mods_) {
            if (to_lower_ascii(m.name) == mod_name_low) {
                out_err = "Mod already loaded: " + m.name;
                return false;
            }
        }
    }

    HMODULE hMod = LoadLibraryW(p.wstring().c_str());
    if (!hMod) {
        out_err = "LoadLibraryW failed (err=" + std::to_string(GetLastError()) + ")";
        return false;
    }

    auto init_fn = reinterpret_cast<FcModInitFn>(
        reinterpret_cast<uintptr_t>(GetProcAddress(hMod, FC_MOD_INIT_EXPORT_NAME)));
    auto shutdown_fn = reinterpret_cast<FcModShutdownFn>(
        reinterpret_cast<uintptr_t>(GetProcAddress(hMod, "fc_mod_shutdown")));

    if (!init_fn || !shutdown_fn) {
        FreeLibrary(hMod);
        out_err = "Mod DLL missing required C-ABI exports (fc_mod_init_v4 / fc_mod_shutdown)";
        return false;
    }

    auto owner = std::make_shared<core::CallbackOwner>(to_lower_ascii(effective_id));
    bool registered;
    {
        std::lock_guard lock(mods_mu_);
        registered = owners_.emplace(hMod, owner).second;
    }
    if (!registered) {
        FreeLibrary(hMod);
        out_err = "Module is already initializing";
        return false;
    }
    FcResult res = FC_ERR_INTERNAL;
    try { res = init_fn(&host_api_); }
    catch (...) { fc::log::error("modhost", "Mod initialization threw"); }
    if (out_init_rc) *out_init_rc = res;
    if (res != FC_OK) {
        retire_callbacks(hMod, owner);
        ipc_server_.unregister_all_mod_methods(effective_id);
        if (!resource_registry_.rollback_mod(effective_id)) {
            out_err = "Hook rollback failed; restart required";
            if (out_init_rc) *out_init_rc = FC_ERR_INTERNAL;
            return false;
        }
        if (!raw_mod_code_published_.load()) FreeLibrary(hMod);
        if (res == FC_ERR_CONFLICT) {
            out_err = "startup conflict detected (FC_ERR_CONFLICT); rolled back all claims and hooks";
        } else if (res == FC_ERR_YIELDED) {
            out_err = "mod self-yielded during startup (FC_ERR_YIELDED)";
        } else {
            out_err = "fc_mod_init_v4 returned error code " + std::to_string(static_cast<int>(res));
        }
        return false;
    }

    {
        std::lock_guard<std::mutex> lk(mods_mu_);
        loaded_mods_.push_back(LoadedMod{mod_name, effective_id, p.wstring(), hMod, shutdown_fn, owner});
    }

    out_name = mod_name;
    fc::log::info("modhost", "loaded C-ABI mod", {
        {"id", effective_id},
        {"name", mod_name},
        {"path", fc::pe::wide_to_utf8(p.wstring())}
    });
    return true;
}

bool RuntimeHost::unload_mod(const std::string& name, std::string& out_err) {
    if (name.empty()) {
        out_err = "Empty mod name";
        return false;
    }

    const std::string needle = to_lower_ascii(name);
    LoadedMod target{};
    bool found = false;
    {
        std::lock_guard<std::mutex> lk(mods_mu_);
        for (auto it = loaded_mods_.begin(); it != loaded_mods_.end(); ++it) {
            if (to_lower_ascii(it->name) == needle ||
                to_lower_ascii(fc::pe::wide_to_utf8(it->path)) == needle) {
                it->closing = true;
                target = *it;
                found = true;
                break;
            }
        }
    }

    if (!found) {
        out_err = "Loaded mod not found: " + name;
        return false;
    }

    retire_callbacks(target.handle, target.owner);
    const std::string effective_id = target.manifest_id;
    ipc_server_.unregister_all_mod_methods(effective_id);
    if (!resource_registry_.rollback_mod(effective_id)) {
        out_err = "Hook rollback failed; restart required";
        return false;
    }
    if (target.shutdown_fn) {
        if (engine_tick_pump_.is_active()) {
            bool done = false;
            std::string task_err;
            if (!run_on_engine_thread(
                    ipc_server_.engine_queue(),
                    [fn = target.shutdown_fn]() {
                        try { fn(); }
                        catch (...) { fc::log::error("modhost", "Mod shutdown threw"); }
                        return true;
                    },
                    3000u,
                    false,
                    done,
                    task_err)) {
                // Ownership is closed; keep its position for a retry or reverse-order teardown.
                out_err = "Failed to run mod shutdown on engine thread: " + task_err;
                return false;
            }
        } else {
            try { target.shutdown_fn(); } catch (...) { fc::log::error("modhost", "Mod shutdown threw"); }
        }
    }

    remove_manifest_rules(effective_id);
    {
        std::lock_guard lock(mods_mu_);
        std::erase_if(loaded_mods_, [&](auto& m) { return m.handle == target.handle; });
    }
    const bool retain = raw_mod_code_published_.load();
    if (target.handle && !retain) FreeLibrary(target.handle);
    fc::log::info("modhost", retain ? "Retired mod; code retained until exit" : "Unloaded mod", {{"name", target.name}});
    return true;
}

void RuntimeHost::ensure_mod_resolution_plan() {
    std::call_once(plan_once_, &RuntimeHost::build_mod_resolution_plan, this);
}

void RuntimeHost::build_mod_resolution_plan() {
    std::error_code ec;
    const std::filesystem::path rt_dir(runtime_dir_);
    const std::filesystem::path install_root = fc::install_root(rt_dir);
    const std::filesystem::path default_mods_dir = install_root / L"mods";

    const std::wstring env_mods = get_env_wstr(L"FC_MODS_DIR");
    const std::filesystem::path mods_dir = env_mods.empty()
        ? default_mods_dir
        : std::filesystem::path(env_mods);

    std::filesystem::path data_root = get_env_wstr(L"FC_MOD_DATA_DIR");
    std::string root_err;
    if (data_root.empty()) {
        data_root = fc::state::default_moddata_root_for(install_root);
    }

    std::filesystem::path assets_root = get_env_wstr(L"FC_SHARED_ASSETS_DIR");
    if (assets_root.empty()) {
        assets_root = fc::assets::default_shared_assets_root_for(install_root);
    }

    bool force_launch = false;
    wchar_t fl_buf[16]{};
    if (GetEnvironmentVariableW(L"FC_FORCE_LAUNCH", fl_buf, static_cast<DWORD>(std::size(fl_buf))) > 0) {
        force_launch = (fl_buf[0] == L'1' || fl_buf[0] == L't' || fl_buf[0] == L'T');
    }

    fc::conflict::SolveOptions solve_opts{};
    solve_opts.force_launch = force_launch;
    {
        std::lock_guard<std::mutex> slk(state_mu_);
        solve_opts.host_build = host_build_.empty() ? fc::conflict::kDefaultHostBuild : host_build_;
        solve_opts.host_profile = host_profile_.empty() ? fc::conflict::kDefaultHostProfile : host_profile_;
        solve_opts.runtime_profile = runtime_profile_.empty() ? fc::conflict::kDefaultRuntimeProfile : runtime_profile_;
    }
    solve_opts.check_external_assets = true;
    solve_opts.shared_assets_root = assets_root;
    solve_opts.moddata_root = data_root;
    solve_opts.default_mods_dir = default_mods_dir;
    solve_opts.verification_cache_root = fc::state::default_verification_cache_root(data_root);

    std::string lease_err;
    if (!assets_root.empty() && std::filesystem::is_directory(assets_root, ec)) {
        asset_read_lease_.acquire(assets_root, lease_err);
    }
    solve_opts.asset_lease = &asset_read_lease_;
    const bool state_ready = fc::state::validate_state_dir_not_protected(data_root, {mods_dir, assets_root}, root_err)
        && state_lease_.acquire(data_root, false, root_err);
    auto discovered = fc::audit::resolve_installed_mods(mods_dir, solve_opts);
    if (!state_ready) {
        discovered.resolution.diagnostics.push_back({conflict::Severity::Fatal, "state_unavailable", "", "", "", "blocked", root_err});
    }
    const bool needs_assets = std::any_of(discovered.manifests.begin(), discovered.manifests.end(), [&](const auto& m) {
        return !m.external_assets.empty() && std::find(discovered.resolution.load_order.begin(),
            discovered.resolution.load_order.end(), m.id) != discovered.resolution.load_order.end();
    });
    if (!needs_assets && asset_read_lease_.active()) {
        asset_read_lease_.release();
    } else if (needs_assets && !asset_read_lease_.active() && std::filesystem::exists(assets_root, ec)) {
        discovered.resolution.diagnostics.push_back({conflict::Severity::Fatal, "asset_store_busy", "", "", "", "blocked",
                                                      lease_err.empty() ? "Cannot acquire shared asset read lease" : lease_err});
    } else if (needs_assets && asset_read_lease_.active()) {
        // Only profile-required declarations have been verified. Others are resolved lazily.
        for (const auto& mod : discovered.resolution.mods) {
            for (const auto& [id, path] : mod.pinned_assets) {
                verified_asset_paths_[to_lower_ascii(mod.id) + "|" + to_lower_ascii(id)] =
                    fc::pe::wide_to_utf8(path.wstring());
            }
        }
    }
    auto& plan = discovered.resolution;
    auto& manifests = discovered.manifests;
    resource_registry_.seed_manifests(manifests);
    fc::log::info("modhost", "resolved unified mod dependency & conflict plan", {
        {"mods_discovered", std::to_string(plan.mods.size())},
        {"load_order_count", std::to_string(plan.load_order.size())},
        {"fatal_errors", plan.has_fatal_errors() ? "true" : "false"},
        {"semantic_conflicts", plan.has_semantic_conflicts() ? "true" : "false"},
        {"force_launch", force_launch ? "true" : "false"}
    });

    for (const auto& d : plan.diagnostics) {
        if (d.severity == fc::conflict::Severity::Fatal || d.severity == fc::conflict::Severity::Conflict) {
            fc::log::warn("modhost", "mod conflict diagnostic", {
                {"severity", fc::conflict::severity_to_string(d.severity)},
                {"kind", d.kind},
                {"mod_a", d.mod_a},
                {"mod_b", d.mod_b},
                {"resource", d.resource},
                {"action", d.action_taken},
                {"msg", d.message}
            });
        } else {
            fc::log::info("modhost", "mod resolution note", {
                {"kind", d.kind},
                {"mod_a", d.mod_a},
                {"mod_b", d.mod_b},
                {"resource", d.resource},
                {"action", d.action_taken}
            });
        }
    }

    std::lock_guard<std::mutex> lk(mods_mu_);
    for (const auto& manifest : manifests) {
        const auto id = to_lower_ascii(manifest.id);
        const std::filesystem::path dir(discovered.dirs.at(id));
        manifest_records_[id] = manifest;
        if (!manifest.runtime_dll.empty()) manifest_dll_paths_[id] = (dir / fc::pe::utf8_to_wide(manifest.runtime_dll)).wstring();
        for (const auto& rel : manifest.rules) manifest_rule_paths_[id].push_back((dir / fc::pe::utf8_to_wide(rel)).wstring());
        auto& required = required_by_mod_[id];
        for (const auto& dep : manifest.depends) required.push_back(to_lower_ascii(dep.mod));
    }
    mod_resolution_ = std::move(plan);
    manifest_fingerprints_ = std::move(discovered.fingerprints);
    manifest_dirs_ = std::move(discovered.dirs);
    moddata_root_ = std::move(discovered.data_root);
    shared_assets_root_ = std::move(assets_root);
}

void RuntimeHost::remove_manifest_rules(const std::string& id) {
    const auto key = to_lower_ascii(id);
    std::vector<uint64_t> w_ids;
    std::vector<uint64_t> a_ids;
    {
        std::lock_guard<std::mutex> lk(mods_mu_);
        if (auto ids = world_rule_ids_.extract(key)) {
            w_ids = std::move(ids.mapped());
        }
        if (auto ids = asset_rule_ids_.extract(key)) {
            a_ids = std::move(ids.mapped());
        }
    }
    for (auto rule : w_ids) world_composer_.remove_rule(rule);
    for (auto rule : a_ids) asset_composer_.remove_rule(rule);
}

bool RuntimeHost::load_manifest_rules_if_present() {
    ensure_mod_resolution_plan();

    struct RuleJob {
        std::string               id;
        std::vector<std::wstring> files;
    };
    std::vector<RuleJob> jobs;
    {
        std::lock_guard<std::mutex> lk(mods_mu_);
        for (const auto& id : mod_resolution_.load_order) {
            const std::string low_id = to_lower_ascii(id);
            if (std::any_of(mod_resolution_.mods.begin(), mod_resolution_.mods.end(), [&](const auto& m) {
                    return to_lower_ascii(m.id) == low_id && m.state != conflict::LifecycleState::Active;
                })) continue;
            auto rit = manifest_rule_paths_.find(low_id);
            if (rit == manifest_rule_paths_.end() || rit->second.empty()) continue;
            jobs.push_back(RuleJob{id, rit->second});
        }
    }

    auto split_json_array = [](std::string_view arr) -> std::vector<std::string> {
        std::vector<std::string> out;
        size_t i = 0;
        fc::json::detail::skip_ws(arr, i);
        if (i >= arr.size() || arr[i] != '[') return out;
        ++i;
        while (i < arr.size()) {
            fc::json::detail::skip_ws(arr, i);
            if (i < arr.size() && arr[i] == ']') break;
            std::string elem;
            if (!fc::json::detail::skip_value(arr, i, elem)) break;
            out.push_back(std::move(elem));
            fc::json::detail::skip_ws(arr, i);
            if (i < arr.size() && arr[i] == ',') ++i;
            else break;
        }
        return out;
    };

    auto parse_vec3 = [&](std::string_view obj, std::string_view key, float out3[3]) -> bool {
        std::string raw;
        if (!fc::json::extract_raw_param(obj, key, raw)) return false;
        const auto elems = split_json_array(raw);
        if (elems.size() != 3u) return false;
        for (size_t k = 0; k < 3u; ++k) {
            out3[k] = static_cast<float>(std::strtod(elems[k].c_str(), nullptr));
        }
        return true;
    };

    for (const auto& job : jobs) {
        size_t world_added = 0;
        size_t asset_added = 0;
        for (const auto& file_path : job.files) {
            std::ifstream ifs(std::filesystem::path(file_path), std::ios::binary);
            if (!ifs) {
                fc::log::error("modhost", "Declared rules file missing", {{"id", job.id}});
                return false;
            }
            std::ostringstream ss;
            ss << ifs.rdbuf();
            const std::string raw = ss.str();

            std::string w_arr, a_arr;
            const bool world_rules = fc::json::extract_raw_param(raw, "world_rules", w_arr);
            const bool asset_rules = fc::json::extract_raw_param(raw, "asset_rules", a_arr);
            if ((!world_rules && !asset_rules) || (world_rules && !w_arr.starts_with('[')) ||
                (asset_rules && !a_arr.starts_with('['))) {
                fc::log::error("modhost", "Invalid declared rules file", {{"id", job.id}});
                return false;
            }
            if (world_rules) {
                for (const auto& elem : split_json_array(w_arr)) {
                    fc::bf1::factory::WorldRule wr{};
                    std::string act;
                    if (!fc::json::extract_string_param(elem, "action", act)) return false;
                    act = to_lower_ascii(act);
                    if (act == "replace" || act == "replace_mesh") wr.action = fc::bf1::factory::RuleAction::ReplaceMesh;
                    else if (act == "move") wr.action = fc::bf1::factory::RuleAction::Move;
                    else if (act == "disable_collision") wr.action = fc::bf1::factory::RuleAction::DisableCollision;
                    else if (act == "delete") wr.action = fc::bf1::factory::RuleAction::Delete;
                    else return false;

                    fc::json::extract_string_param(elem, "entity_class", wr.entity_class);
                    if (wr.entity_class.empty()) wr.entity_class = "*";
                    fc::json::extract_string_param(elem, "match_asset", wr.match_asset);
                    fc::json::extract_string_param(elem, "replace_asset", wr.replace_asset);

                    double rad = 0.0;
                    if (parse_vec3(elem, "center", wr.center) && fc::json::extract_double_param(elem, "radius", rad) && rad > 0.0) {
                        wr.has_bounds = true;
                        wr.radius = static_cast<float>(rad);
                    }
                    wr.has_offset = parse_vec3(elem, "offset", wr.offset);
                    wr.has_target_pos = parse_vec3(elem, "target_pos", wr.target_pos);
                    const uint64_t rid = world_composer_.add_rule(std::move(wr));
                    {
                        std::lock_guard<std::mutex> lk(mods_mu_);
                        world_rule_ids_[to_lower_ascii(job.id)].push_back(rid);
                    }
                    ++world_added;
                }
            }

            if (asset_rules) {
                for (const auto& elem : split_json_array(a_arr)) {
                    std::string kind_str = "replace_weapon";
                    fc::json::extract_string_param(elem, "kind", kind_str);
                    fc::bf1::assets::AssetRuleKind kind{};
                    if (!fc::bf1::assets::AssetComposer::parse_rule_kind(kind_str, kind)) return false;

                    fc::bf1::assets::AssetRule ar{};
                    ar.kind = kind;
                    fc::json::extract_string_param(elem, "match", ar.match);
                    fc::json::extract_string_param(elem, "view", ar.view);
                    if (ar.view.empty()) ar.view = "both";
                    fc::json::extract_string_param(elem, "target", ar.target_mesh);
                    if (ar.target_mesh.empty()) return false;
                    double idx_d = -1.0;
                    if (fc::json::extract_double_param(elem, "index", idx_d)) {
                        ar.part_index = static_cast<int32_t>(idx_d);
                    }
                    fc::json::extract_bool_param(elem, "allow_cross_type", ar.allow_cross_type);
                    const uint64_t rid = asset_composer_.add_rule(std::move(ar));
                    {
                        std::lock_guard<std::mutex> lk(mods_mu_);
                        asset_rule_ids_[to_lower_ascii(job.id)].push_back(rid);
                    }
                    ++asset_added;
                }
            }
        }
        if (world_added > 0 || asset_added > 0) {
            fc::log::info("modhost", "auto-loaded declarative rules from manifest mod", {
                {"id", job.id},
                {"world_rules", std::to_string(world_added)},
                {"asset_rules", std::to_string(asset_added)}
            });
        }
    }
    return true;
}

bool RuntimeHost::load_manifest_mods_for_stage(const std::string& target_stage) {
    ensure_mod_resolution_plan();

    const std::string stage_low = to_lower_ascii(target_stage);

    struct LoadJob {
        std::string  id;
        std::wstring dll_path;
        int32_t      load_order = -1;
    };
    std::vector<LoadJob> jobs;
    {
        std::lock_guard<std::mutex> lk(mods_mu_);
        if (mod_resolution_.has_fatal_errors() ||
            (mod_resolution_.has_semantic_conflicts() && !mod_resolution_.force_launched)) return false;
        for (const auto& id : mod_resolution_.load_order) {
            const std::string low_id = to_lower_ascii(id);
            const auto* st = static_cast<const fc::conflict::ResolvedModState*>(nullptr);
            for (const auto& m : mod_resolution_.mods) {
                if (to_lower_ascii(m.id) == low_id) {
                    st = &m;
                    break;
                }
            }
            if (!st || st->state != fc::conflict::LifecycleState::Active) continue;
            if (to_lower_ascii(st->load_stage) != stage_low) continue;
            auto pit = manifest_dll_paths_.find(low_id);
            if (pit == manifest_dll_paths_.end() || pit->second.empty()) continue;
            jobs.push_back(LoadJob{st->id, pit->second, st->load_order});
        }
    }

    for (const auto& job : jobs) {
        if (unload_requested_.load()) return false;
        std::string loaded_name;
        std::string err;
        FcResult init_rc = FC_OK;
        if (!load_mod(job.dll_path, loaded_name, err, job.id, &init_rc)) {
            fc::log::warn("modhost", "failed to load manifest mod", {
                {"id", job.id},
                {"stage", stage_low},
                {"order", std::to_string(job.load_order)},
                {"rc", std::to_string(static_cast<int>(init_rc))},
                {"path", fc::pe::wide_to_utf8(job.dll_path)},
                {"error", err}
            });
            bool blocks_dependent = false;
            {
                std::lock_guard<std::mutex> lk(mods_mu_);
                for (auto& m : mod_resolution_.mods) {
                    if (to_lower_ascii(m.id) == to_lower_ascii(job.id)) {
                        if (init_rc == FC_ERR_CONFLICT) {
                            m.state = fc::conflict::LifecycleState::ConflictBlocked;
                        } else if (init_rc == FC_ERR_YIELDED) {
                            m.state = fc::conflict::LifecycleState::Yielded;
                        } else {
                            m.state = fc::conflict::LifecycleState::Failed;
                        }
                        m.reason = err;
                        break;
                    }
                }
                if (init_rc == FC_ERR_YIELDED) {
                    const auto yielded = to_lower_ascii(job.id);
                    for (const auto& id : mod_resolution_.load_order) {
                        const auto& deps = required_by_mod_[to_lower_ascii(id)];
                        if (std::find(deps.begin(), deps.end(), yielded) != deps.end()) {
                            blocks_dependent = true;
                            break;
                        }
                    }
                }
            }
            if (init_rc != FC_ERR_YIELDED) return false;
            remove_manifest_rules(job.id);
            if (blocks_dependent) return false;
        } else {
            fc::log::info("modhost", "loaded manifest mod (topological order)", {
                {"id", job.id},
                {"stage", stage_low},
                {"order", std::to_string(job.load_order)},
                {"name", loaded_name}
            });
        }
    }

    // External Byte Integrity Audit after this stage finishes loading
    const auto audit_diags = resource_registry_.audit_managed_hooks();
    for (const auto& ad : audit_diags) {
        fc::log::warn("modhost", "external hook byte integrity audit failure", {
            {"stage", stage_low},
            {"owner", ad.mod_a},
            {"resource", ad.resource},
            {"detail", ad.message}
        });
    }

    if (!audit_diags.empty()) return false;
    {
        std::lock_guard<std::mutex> lk(mods_mu_);
        mod_stage_completed_ = stage_low;
    }
    return true;
}

fc::conflict::ResolutionResult RuntimeHost::build_merged_diagnostics_snapshot() {
    ensure_mod_resolution_plan();
    fc::conflict::ResolutionResult snap;
    {
        std::lock_guard<std::mutex> lk(mods_mu_);
        snap = mod_resolution_;
    }

    for (auto& m : snap.mods) {
        fc::core::RuntimeStateOverride ov{};
        if (resource_registry_.get_mod_runtime_state(m.id, ov)) {
            m.state = ov.state;
            if (!ov.reason.empty()) m.reason = ov.reason;
        }
        const auto rt_claims = resource_registry_.claims_for_mod(m.id);
        for (const auto& c : rt_claims) {
            if (std::find(m.claimed_resources.begin(), m.claimed_resources.end(), c) == m.claimed_resources.end()) {
                m.claimed_resources.push_back(c);
            }
        }
    }

    const auto rt_diags = resource_registry_.runtime_diagnostics();
    snap.diagnostics.insert(snap.diagnostics.end(), rt_diags.begin(), rt_diags.end());
    return snap;
}

void RuntimeHost::register_ipc_methods() {
    ipc_server_.register_method("ping", [](const std::string&, std::string& out_res, std::string&) {
        out_res = "{\"pong\":true,\"version\":" + fc::json::quote(kRuntimeVersion) +
                  ",\"pid\":" + std::to_string(GetCurrentProcessId()) + "}";
        return true;
    });

    ipc_server_.register_method("get_mod_diagnostics", [this](const std::string&, std::string& out_res, std::string&) {
        const auto snap = build_merged_diagnostics_snapshot();
        std::string stage;
        {
            std::lock_guard<std::mutex> lk(mods_mu_);
            stage = mod_stage_completed_;
        }
        out_res = fc::conflict::format_diagnostics_json(snap, stage);
        return true;
    });

    ipc_server_.register_method("refresh_mod_config_snapshot", [this](const std::string& params, std::string& out_res, std::string& out_err) {
        std::string mod_id;
        if (!fc::json::extract_string_param(params, "mod_id", mod_id) || mod_id.empty()) {
            out_err = "missing mod_id";
            return false;
        }
        const FcResult rc = refresh_mod_config_snapshot_abi(mod_id.c_str());
        if (rc != FC_OK) {
            out_err = "refresh_mod_config_snapshot failed with code " + std::to_string(static_cast<int>(rc));
            return false;
        }
        const auto snap = build_merged_diagnostics_snapshot();
        std::string gcfg;
        bool has_gcfg = false;
        for (const auto& m : snap.mods) {
            if (to_lower_ascii(m.id) == to_lower_ascii(mod_id)) {
                has_gcfg = m.has_gameplay_config;
                gcfg = m.gameplay_config_sha256;
                break;
            }
        }
        out_res = "{\"ok\":true,\"mod_id\":" + fc::json::quote(mod_id) +
                  ",\"has_gameplay_config\":" + std::string(has_gcfg ? "true" : "false") +
                  ",\"gameplay_config_sha256\":" + fc::json::quote(gcfg) + "}";
        return true;
    });

    ipc_server_.register_method("status", [this](const std::string&, std::string& out_res, std::string&) {
        size_t mod_count = 0;
        {
            std::lock_guard<std::mutex> mlk(mods_mu_);
            mod_count = loaded_mods_.size();
        }
        const auto lsx_tel = offline_bootstrap_.telemetry();
        const auto tick_st = engine_tick_pump_.get_status();
        const auto cam_st = camera_controller_.get_status();
        const std::string stage_str = current_lifecycle_stage();
        char dt_buf[32]{};
        std::snprintf(dt_buf, sizeof(dt_buf), "%.3f", tick_st.last_dt_ms);
        std::lock_guard<std::mutex> lk(state_mu_);
        out_res = "{"
            "\"version\":" + fc::json::quote(kRuntimeVersion) + ","
            "\"stage\":" + fc::json::quote(stage_str) + ","
            "\"render_ready\":" + std::string(cam_st.render_hooked ? "true" : "false") + ","
            "\"instance_id\":" + fc::json::quote(instance_id_) + ","
            "\"host_profile\":" + fc::json::quote(host_profile_) + ","
            "\"host_build\":" + fc::json::quote(host_build_) + ","
            "\"datapack_version\":" + fc::json::quote(datapack_version_) + ","
            "\"runtime_profile\":" + fc::json::quote(runtime_profile_) + ","
            "\"dedicated_bootstrap_armed\":" + std::string(dedicated_bootstrap_.active() ? "true" : "false") + ","
            "\"dedicated_mode\":" + std::string(dedicated_bootstrap_.initialized() ? "true" : "false") + ","
            "\"ipc_pipe\":" + fc::json::quote(fc::pe::wide_to_utf8(ipc_pipe_name_)) + ","
            "\"pid\":" + std::to_string(GetCurrentProcessId()) + ","
            "\"module\":" + fc::json::quote(host_fingerprint_.module_name) + ","
            "\"module_path\":" + fc::json::quote(host_fingerprint_.file_path_utf8) + ","
            "\"file_size\":" + std::to_string(host_fingerprint_.file_size) + ","
            "\"sha256\":" + fc::json::quote(host_fingerprint_.sha256_hex) + ","
            "\"time_date_stamp\":" + fc::json::hex_u64(host_fingerprint_.time_date_stamp) + ","
            "\"image_base\":" + fc::json::hex_u64(host_fingerprint_.image_base) + ","
            "\"size_of_image\":" + fc::json::hex_u64(host_fingerprint_.size_of_image) + ","
            "\"active_hooks\":" + std::to_string(hook_hub_.active_target_count()) + ","
            "\"loaded_mods\":" + std::to_string(mod_count) + ","
            "\"rtti_probed\":" + std::string(rtti_probed_ ? "true" : "false") + ","
            "\"rtti_type_count\":" + std::to_string(rtti_catalog_.types.size()) + ","
            "\"first_type_info_ptr_rva\":" + fc::json::hex_u64(rtti_catalog_.discovery.first_type_info_ptr_rva) + ","
            "\"engine_tick\":{"
                "\"active\":" + std::string(tick_st.active ? "true" : "false") + ","
                "\"hooked\":" + std::string(tick_st.hooked ? "true" : "false") + ","
                "\"tick_source\":" + fc::json::quote(tick_st.tick_source) + ","
                "\"target_rva\":" + fc::json::hex_u64(tick_st.target_rva) + ","
                "\"tick_count\":" + std::to_string(tick_st.tick_count) + ","
                "\"thread_id\":" + std::to_string(tick_st.thread_id) + ","
                "\"last_dt_ms\":" + std::string(dt_buf) + ","
                "\"level_transitions\":" + std::to_string(tick_st.level_transitions) + ","
                "\"queue_pending\":" + std::to_string(tick_st.queue_stats.pending_count) + ","
                "\"queue_generation\":" + std::to_string(tick_st.queue_stats.generation) + ","
                "\"queue_executed\":" + std::to_string(tick_st.queue_stats.total_executed) + ","
                "\"queue_expired\":" + std::to_string(tick_st.queue_stats.total_expired) + ","
                "\"queue_invalidated\":" + std::to_string(tick_st.queue_stats.total_invalidated) + ","
                "\"queue_rejected\":" + std::to_string(tick_st.queue_stats.total_rejected) +
            "},"
            "\"render\":{"
                "\"ready\":" + std::string(cam_st.render_hooked ? "true" : "false") + ","
                "\"camera_hooked\":" + std::string(cam_st.render_hooked ? "true" : "false") + ","
                "\"world_view_hooked\":" + std::string(cam_st.world_view_hooked ? "true" : "false") + ","
                "\"hooked_frames\":" + std::to_string(cam_st.hooked_frames) + ","
                "\"thread_id\":" + std::to_string(cam_st.thread_id) +
            "},"
            "\"offline_platform\":{"
                "\"active\":" + std::string(lsx_tel.active ? "true" : "false") + ","
                "\"lsx_port\":" + std::to_string(lsx_tel.lsx_port) + ","
                "\"persona_id\":" + std::to_string(lsx_tel.persona_id) + ","
                "\"user_id\":" + std::to_string(lsx_tel.user_id) + ","
                "\"player_name\":" + fc::json::quote(lsx_tel.player_name) + ","
                "\"ws2_hooked\":" + std::string(lsx_tel.ws2_hooked ? "true" : "false") + ","
                "\"reg_virtualized\":" + std::string(lsx_tel.reg_virtualizer_ready ? "true" : "false") + ","
                "\"platform_check_hooked\":" + std::string(lsx_tel.platform_check_hooked ? "true" : "false") + ","
                "\"lsx_connections\":" + std::to_string(lsx_tel.lsx_connections) + ","
                "\"lsx_requests\":" + std::to_string(lsx_tel.lsx_requests) +
            "},"
            "\"lifecycle_qpc\":{"
                "\"stage0_ready\":" + std::to_string(stage0_ready_qpc_.load(std::memory_order_acquire)) + ","
                "\"first_reg_query\":" + std::to_string(lsx_tel.first_reg_query_qpc) + ","
                "\"first_lsx_connect\":" + std::to_string(lsx_tel.first_lsx_connect_qpc) + ","
                "\"reflection_ready\":" + std::to_string(reflection_ready_qpc_.load(std::memory_order_acquire)) + ","
                "\"engine_ready\":" + std::to_string(engine_ready_qpc_.load(std::memory_order_acquire)) + ","
                "\"mods_ready\":" + std::to_string(mods_ready_qpc_.load(std::memory_order_acquire)) + ","
                "\"render_ready\":" + std::to_string(render_ready_qpc_.load(std::memory_order_acquire)) +
            "},"
            "\"log_path\":" + fc::json::quote(fc::pe::wide_to_utf8(fc::log::Logger::instance().log_path())) +
            "}";
        return true;
    });

    ipc_server_.register_method("probe_rtti", [this](const std::string&, std::string& out_res, std::string& err) {
        fc::pe::ModuleFingerprint fp_copy;
        {
            std::lock_guard<std::mutex> lk(state_mu_);
            fp_copy = host_fingerprint_;
        }

        fc::bf1::rtti::TypeInfoCatalog cat;
        const bool ok = fc::bf1::rtti::discover_and_build_catalog(fp_copy, cat);
        {
            std::lock_guard<std::mutex> lk(state_mu_);
            rtti_probed_ = true;
            if (ok) {
                rtti_catalog_ = std::move(cat);
            }
        }

        if (!ok) {
            err = "FirstTypeInfo discovery failed (host process may not be unpacked BF1)";
            return false;
        }

        std::lock_guard<std::mutex> lk(state_mu_);
        const bool has_soldier = rtti_catalog_.find_by_name("ClientSoldierEntity") != nullptr;
        const bool has_vehicle = rtti_catalog_.find_by_name("ClientVehicleEntity") != nullptr;
        const bool has_static  = rtti_catalog_.find_by_name("StaticModelGroupEntityData") != nullptr;
        const bool has_weapon  = rtti_catalog_.find_by_name("SoldierWeaponUnlockAsset") != nullptr;

        out_res = "{"
            "\"found\":true,"
            "\"method\":" + fc::json::quote(rtti_catalog_.discovery.method) + ","
            "\"type_count\":" + std::to_string(rtti_catalog_.types.size()) + ","
            "\"first_type_info_va\":" + fc::json::hex_u64(rtti_catalog_.discovery.first_type_info_va) + ","
            "\"first_type_info_ptr_rva\":" + fc::json::hex_u64(rtti_catalog_.discovery.first_type_info_ptr_rva) + ","
            "\"code_ref_count\":" + std::to_string(rtti_catalog_.discovery.code_refs.size()) + ","
            "\"key_classes\":{"
                "\"ClientSoldierEntity\":" + std::string(has_soldier ? "true" : "false") + ","
                "\"ClientVehicleEntity\":" + std::string(has_vehicle ? "true" : "false") + ","
                "\"StaticModelGroupEntityData\":" + std::string(has_static ? "true" : "false") + ","
                "\"SoldierWeaponUnlockAsset\":" + std::string(has_weapon ? "true" : "false") +
            "}"
            "}";
        return true;
    });

    ipc_server_.register_method("dump_typeinfo", [this](const std::string& params, std::string& out_res, std::string& err) {
        std::string custom_path;
        fc::json::extract_string_param(params, "output", custom_path);

        const std::filesystem::path rt_p(runtime_dir_);
        const std::filesystem::path dump_base = (_wcsicmp(rt_p.filename().c_str(), L"bin") == 0) ? rt_p.parent_path() : rt_p;
        std::wstring out_wpath = custom_path.empty()
            ? (dump_base / L"dumps" / L"bf1_typeinfo.json").wstring()
            : fc::pe::utf8_to_wide(custom_path);

        bool need_probe = false;
        fc::pe::ModuleFingerprint fp_copy;
        {
            std::lock_guard<std::mutex> lk(state_mu_);
            fp_copy = host_fingerprint_;
            need_probe = rtti_catalog_.types.empty();
        }

        if (need_probe) {
            fc::bf1::rtti::TypeInfoCatalog cat;
            if (!fc::bf1::rtti::discover_and_build_catalog(fp_copy, cat)) {
                err = "FirstTypeInfo discovery failed; nothing to dump";
                return false;
            }
            std::lock_guard<std::mutex> lk(state_mu_);
            rtti_probed_ = true;
            rtti_catalog_ = std::move(cat);
        }

        bool dumped = false;
        size_t count = 0;
        {
            std::lock_guard<std::mutex> lk(state_mu_);
            dumped = fc::bf1::rtti::dump_catalog_to_json(rtti_catalog_, &host_fingerprint_, out_wpath);
            count = rtti_catalog_.types.size();
        }

        if (!dumped) {
            err = "Failed to write JSON dump file";
            return false;
        }

        const std::string path_utf8 = fc::pe::wide_to_utf8(out_wpath);
        fc::log::info("typeinfo", "dumped TypeInfo catalog to JSON", {
            {"path", path_utf8},
            {"count", std::to_string(count)}
        });

        out_res = "{\"dumped\":true,\"type_count\":" + std::to_string(count) +
                  ",\"path\":" + fc::json::quote(path_utf8) + "}";
        return true;
    });

    ipc_server_.register_method("world_status", [this](const std::string&, std::string& out_res, std::string&) {
        const auto ws = world_service_.read_world_status();
        const auto cam_st = camera_controller_.get_status();
        const auto tick_st = engine_tick_pump_.get_status();
        char fov_buf[32]{};
        std::snprintf(fov_buf, sizeof(fov_buf), "%.4f", ws.camera.fov_y_rad * 57.2957795f);

        out_res = "{"
            "\"ready\":" + std::string(ws.singletons_resolved ? "true" : "false") + ","
            "\"engine_tick_active\":" + std::string(tick_st.active ? "true" : "false") + ","
            "\"tick_source\":" + fc::json::quote(tick_st.tick_source) + ","
            "\"engine_ticks\":" + std::to_string(tick_st.tick_count) + ","
            "\"queue_pending\":" + std::to_string(tick_st.queue_stats.pending_count) + ","
            "\"camera_hooked\":" + std::string(cam_st.render_hooked ? "true" : "false") + ","
            "\"world_view_hooked\":" + std::string(cam_st.world_view_hooked ? "true" : "false") + ","
            "\"hooked_frames\":" + std::to_string(cam_st.hooked_frames) + ","
            "\"level_name\":" + fc::json::quote(ws.level_name) + ","
            "\"screen\":[" + std::to_string(ws.screen_width) + "," + std::to_string(ws.screen_height) + "],"
            "\"client_game_context\":" + fc::json::hex_u64(ws.client_game_context_va) + ","
            "\"client_level\":" + fc::json::hex_u64(ws.client_level_va) + ","
            "\"client_game_world\":" + fc::json::hex_u64(ws.client_game_world_va) + ","
            "\"client_player_manager\":" + fc::json::hex_u64(ws.client_player_manager_va) + ","
            "\"game_renderer\":" + fc::json::hex_u64(ws.game_renderer_va) + ","
            "\"dx_renderer\":" + fc::json::hex_u64(ws.dx_renderer_va) + ","
            "\"ray_caster\":" + fc::json::hex_u64(ws.ray_caster_va) + ","
            "\"camera\":{"
                "\"valid\":" + std::string(ws.camera.valid ? "true" : "false") + ","
                "\"pos\":" + fmt_vec3(ws.camera.pos) + ","
                "\"forward\":" + fmt_vec3(ws.camera.forward) + ","
                "\"fov_deg\":" + std::string(fov_buf) +
            "}"
            "}";
        return true;
    });

    ipc_server_.register_method("list_entities", [this](const std::string& params, std::string& out_res, std::string& err) {
        if (!world_service_.is_ready() || !engine_tick_pump_.is_active()) {
            err = "WorldService or engine tick pump is not active";
            return false;
        }

        std::string class_name = "ClientSoldierEntity";
        fc::json::extract_string_param(params, "class", class_name);
        double max_d = 128.0;
        fc::json::extract_double_param(params, "max", max_d);
        const size_t max_n = static_cast<size_t>(max_d < 1.0 ? 1.0 : (max_d > 1024.0 ? 1024.0 : max_d));

        // Ensure RTTI catalog is built so we can look up ClassInfo* by name.
        {
            bool need_rtti = false;
            fc::pe::ModuleFingerprint fp_copy;
            {
                std::lock_guard<std::mutex> lk(state_mu_);
                need_rtti = rtti_catalog_.types.empty();
                fp_copy = host_fingerprint_;
            }
            if (need_rtti) {
                fc::bf1::rtti::TypeInfoCatalog cat;
                if (fc::bf1::rtti::discover_and_build_catalog(fp_copy, cat)) {
                    std::lock_guard<std::mutex> lk(state_mu_);
                    rtti_probed_ = true;
                    rtti_catalog_ = std::move(cat);
                }
            }
        }

        // Enqueue strictly on engine thread and propagate task status explicitly.
        std::vector<fc::bf1::world::EntitySnapshot> entities;
        if (!run_on_engine_thread(
                ipc_server_.engine_queue(),
                [this, class_name, max_n]() {
                    std::lock_guard<std::mutex> lk(state_mu_);
                    return world_service_.enumerate_entities_on_engine_thread(rtti_catalog_, class_name, max_n);
                },
                3000u,
                true,
                entities,
                err)) {
            return false;
        }
        std::ostringstream oss;
        oss << "{\"class\":" << fc::json::quote(class_name)
            << ",\"count\":" << entities.size() << ",\"entities\":[";
        for (size_t i = 0; i < entities.size(); ++i) {
            const auto& e = entities[i];
            char hbuf[64]{};
            std::snprintf(hbuf, sizeof(hbuf), "\"health\":%.1f,\"max_health\":%.1f,\"alive\":%s",
                          e.health, e.max_health, e.alive ? "true" : "false");
            oss << (i == 0 ? "" : ",")
                << "{\"va\":" << fc::json::hex_u64(e.entity_va)
                << ",\"type\":" << fc::json::quote(e.type_name)
                << ",\"data_va\":" << fc::json::hex_u64(e.entity_data_va)
                << ",\"data_type\":" << fc::json::quote(e.data_type_name)
                << ",\"asset\":" << fc::json::quote(e.asset_name)
                << ",\"has_pos\":" << (e.has_transform ? "true" : "false")
                << ",\"pos\":" << fmt_vec3(e.position)
                << "," << hbuf
                << "}";
        }
        oss << "]}";
        out_res = oss.str();
        return true;
    });

    ipc_server_.register_method("raycast", [this](const std::string& params, std::string& out_res, std::string& err) {
        if (!world_service_.is_ready() || !engine_tick_pump_.is_active()) {
            err = "WorldService or engine tick pump is not active";
            return false;
        }

        double max_dist = 500.0;
        double flags_d = 16.0;
        fc::json::extract_double_param(params, "max_distance", max_dist);
        fc::json::extract_double_param(params, "flags", flags_d);

        double fx = 0.0, fy = 0.0, fz = 0.0, tx = 0.0, ty = 0.0, tz = 0.0;
        const bool has_explicit =
            fc::json::extract_double_param(params, "from_x", fx) &&
            fc::json::extract_double_param(params, "from_y", fy) &&
            fc::json::extract_double_param(params, "from_z", fz) &&
            fc::json::extract_double_param(params, "to_x", tx) &&
            fc::json::extract_double_param(params, "to_y", ty) &&
            fc::json::extract_double_param(params, "to_z", tz);

        if (!has_explicit && (!camera_controller_.is_hooked() || !world_service_.read_camera_snapshot().valid)) {
            err = "Camera not available; provide explicit from_*/to_* coordinates";
            return false;
        }

        fc::bf1::world::RayCastSnapshot rc{};
        if (!run_on_engine_thread(
                ipc_server_.engine_queue(),
                [this, has_explicit, fx, fy, fz, tx, ty, tz, max_dist, flags_d]() {
                    if (has_explicit) {
                        float f[3] = {static_cast<float>(fx), static_cast<float>(fy), static_cast<float>(fz)};
                        float t[3] = {static_cast<float>(tx), static_cast<float>(ty), static_cast<float>(tz)};
                        return world_service_.raycast_on_engine_thread(f, t, static_cast<int32_t>(flags_d));
                    }
                    return world_service_.raycast_from_camera_on_engine_thread(
                        static_cast<float>(max_dist), static_cast<int32_t>(flags_d));
                },
                3000u,
                true,
                rc,
                err)) {
            return false;
        }
        char dist_buf[32]{};
        std::snprintf(dist_buf, sizeof(dist_buf), "%.4f", rc.distance);
        out_res = "{"
            "\"ok\":" + std::string(rc.ok ? "true" : "false") + ","
            "\"hit\":" + std::string(rc.hit ? "true" : "false") + ","
            "\"from\":" + fmt_vec3(rc.from) + ","
            "\"to\":" + fmt_vec3(rc.to) + ","
            "\"hit_pos\":" + fmt_vec3(rc.hit_pos) + ","
            "\"hit_normal\":" + fmt_vec3(rc.hit_normal) + ","
            "\"distance\":" + std::string(dist_buf) + ","
            "\"rigid_body\":" + fc::json::hex_u64(rc.rigid_body_va) + ","
            "\"entity\":" + fc::json::hex_u64(rc.entity_va) + ","
            "\"entity_type\":" + fc::json::quote(rc.entity_type_name) + ","
            "\"entity_data\":" + fc::json::quote(rc.entity_data_name) +
            "}";
        return true;
    });

    ipc_server_.register_method("inspect_nearby", [this](const std::string& params, std::string& out_res, std::string& err) {
        if (!world_service_.is_ready() || !engine_tick_pump_.is_active()) {
            err = "WorldService or engine tick pump is not active";
            return false;
        }
        if (!ensure_rtti_catalog()) {
            err = "Failed to initialize RTTI catalog";
            return false;
        }

        double radius = 25.0;
        double max_d = 48.0;
        bool include_smg = true;
        fc::json::extract_double_param(params, "radius", radius);
        fc::json::extract_double_param(params, "max", max_d);
        fc::json::extract_bool_param(params, "include_smg", include_smg);

        double ox = 0.0, oy = 0.0, oz = 0.0;
        bool has_origin =
            fc::json::extract_double_param(params, "x", ox) &&
            fc::json::extract_double_param(params, "y", oy) &&
            fc::json::extract_double_param(params, "z", oz);
        if (!has_origin) {
            const auto cam = world_service_.read_camera_snapshot();
            if (!cam.valid) {
                err = "Camera not available; provide explicit x/y/z coordinates";
                return false;
            }
            ox = cam.pos[0]; oy = cam.pos[1]; oz = cam.pos[2];
        }

        const size_t max_n = static_cast<size_t>(std::clamp(max_d, 1.0, 256.0));
        std::vector<fc::bf1::factory::NearbySceneObject> items;
        if (!run_on_engine_thread(
                ipc_server_.engine_queue(),
                [this, ox, oy, oz, radius, include_smg, max_n]() {
                    float origin[3] = {static_cast<float>(ox), static_cast<float>(oy), static_cast<float>(oz)};
                    std::lock_guard<std::mutex> lk(state_mu_);
                    return world_composer_.inspect_nearby_on_engine_thread(
                        rtti_catalog_, origin, static_cast<float>(radius), include_smg, max_n);
                },
                5000u,
                true,
                items,
                err)) {
            return false;
        }
        std::ostringstream oss;
        oss << "{\"count\":" << items.size() << ",\"objects\":[";
        for (size_t i = 0; i < items.size(); ++i) {
            const auto& o = items[i];
            char dbuf[32]{};
            std::snprintf(dbuf, sizeof(dbuf), "%.2f", o.distance);
            oss << (i == 0 ? "" : ",")
                << "{\"va\":" << fc::json::hex_u64(o.entity_va)
                << ",\"class\":" << fc::json::quote(o.entity_class)
                << ",\"asset\":" << fc::json::quote(o.asset_name)
                << ",\"pos\":" << fmt_vec3(o.pos)
                << ",\"distance\":" << dbuf
                << ",\"active\":" << (o.active ? "true" : "false")
                << ",\"has_physics\":" << (o.has_physics ? "true" : "false")
                << ",\"physics_in_world\":" << (o.physics_in_world ? "true" : "false")
                << ",\"mesh_model\":" << fc::json::hex_u64(o.mesh_model_va)
                << ",\"group_index\":" << o.group_index
                << "}";
        }
        oss << "]}";
        out_res = oss.str();
        return true;
    });

    ipc_server_.register_method("list_loaded_meshes", [this](const std::string& params, std::string& out_res, std::string& err) {
        if (!world_service_.is_ready() || !engine_tick_pump_.is_active()) {
            err = "WorldService or engine tick pump is not active";
            return false;
        }
        if (!ensure_rtti_catalog()) {
            err = "Failed to initialize RTTI catalog";
            return false;
        }

        std::string filter;
        double max_d = 128.0;
        fc::json::extract_string_param(params, "filter", filter);
        fc::json::extract_double_param(params, "max", max_d);
        const size_t max_n = static_cast<size_t>(std::clamp(max_d, 1.0, 512.0));

        std::vector<fc::bf1::factory::LoadedMeshEntry> list;
        if (!run_on_engine_thread(
                ipc_server_.engine_queue(),
                [this, filter, max_n]() {
                    std::lock_guard<std::mutex> lk(state_mu_);
                    return world_composer_.list_loaded_meshes_on_engine_thread(rtti_catalog_, filter, max_n);
                },
                5000u,
                true,
                list,
                err)) {
            return false;
        }
        std::ostringstream oss;
        oss << "{\"count\":" << list.size() << ",\"meshes\":[";
        for (size_t i = 0; i < list.size(); ++i) {
            const auto& m = list[i];
            oss << (i == 0 ? "" : ",")
                << "{\"asset\":" << fc::json::quote(m.asset_name)
                << ",\"class\":" << fc::json::quote(m.entity_class)
                << ",\"mesh_model\":" << fc::json::hex_u64(m.mesh_model_va)
                << ",\"mesh_asset\":" << fc::json::hex_u64(m.mesh_asset_va)
                << ",\"instances\":" << m.instance_count
                << "}";
        }
        oss << "]}";
        out_res = oss.str();
        return true;
    });

    ipc_server_.register_method("world_rule_add", [this](const std::string& params, std::string& out_res, std::string& err) {
        std::string action_str = "delete";
        fc::json::extract_string_param(params, "action", action_str);
        fc::bf1::factory::RuleAction act{};
        if (!fc::bf1::factory::WorldComposer::parse_action(action_str, act)) {
            err = "Invalid action (expected: delete | replace_mesh | move | disable_collision)";
            return false;
        }

        fc::bf1::factory::WorldRule rule{};
        rule.action = act;
        fc::json::extract_string_param(params, "class", rule.entity_class);
        if (rule.entity_class.empty()) rule.entity_class = "*";
        fc::json::extract_string_param(params, "match_asset", rule.match_asset);
        fc::json::extract_string_param(params, "replace_asset", rule.replace_asset);

        if (rule.action == fc::bf1::factory::RuleAction::ReplaceMesh && rule.replace_asset.empty()) {
            err = "replace_mesh rule requires non-empty replace_asset";
            return false;
        }

        double cx = 0.0, cy = 0.0, cz = 0.0, rad = 0.0;
        if (fc::json::extract_double_param(params, "x", cx) &&
            fc::json::extract_double_param(params, "y", cy) &&
            fc::json::extract_double_param(params, "z", cz) &&
            fc::json::extract_double_param(params, "radius", rad) && rad > 0.0) {
            rule.has_bounds = true;
            rule.center[0] = static_cast<float>(cx);
            rule.center[1] = static_cast<float>(cy);
            rule.center[2] = static_cast<float>(cz);
            rule.radius = static_cast<float>(rad);
        }

        double dx = 0.0, dy = 0.0, dz = 0.0;
        if (fc::json::extract_double_param(params, "dx", dx) |
            fc::json::extract_double_param(params, "dy", dy) |
            fc::json::extract_double_param(params, "dz", dz)) {
            rule.has_offset = true;
            rule.offset[0] = static_cast<float>(dx);
            rule.offset[1] = static_cast<float>(dy);
            rule.offset[2] = static_cast<float>(dz);
        }

        double tx = 0.0, ty = 0.0, tz = 0.0;
        if (fc::json::extract_double_param(params, "to_x", tx) &&
            fc::json::extract_double_param(params, "to_y", ty) &&
            fc::json::extract_double_param(params, "to_z", tz)) {
            rule.has_target_pos = true;
            rule.target_pos[0] = static_cast<float>(tx);
            rule.target_pos[1] = static_cast<float>(ty);
            rule.target_pos[2] = static_cast<float>(tz);
        }

        const uint64_t rule_id = world_composer_.add_rule(std::move(rule));

        bool apply_now = true;
        fc::json::extract_bool_param(params, "apply_now", apply_now);

        fc::bf1::factory::ApplyRulesSummary sum{};
        if (apply_now && world_service_.is_ready() && engine_tick_pump_.is_active() && ensure_rtti_catalog()) {
            if (!run_on_engine_thread(
                    ipc_server_.engine_queue(),
                    [this]() {
                        std::lock_guard<std::mutex> lk(state_mu_);
                        return world_composer_.apply_rules_on_engine_thread(rtti_catalog_);
                    },
                    5000u,
                    true,
                    sum,
                    err)) {
                return false;
            }
        }

        out_res = "{"
            "\"rule_id\":" + std::to_string(rule_id) + ","
            "\"matched\":" + std::to_string(sum.entities_matched) + ","
            "\"deleted\":" + std::to_string(sum.entities_deleted) + ","
            "\"replaced\":" + std::to_string(sum.entities_replaced) + ","
            "\"moved\":" + std::to_string(sum.entities_moved) + ","
            "\"collision_disabled\":" + std::to_string(sum.entities_collision_disabled) + ","
            "\"bundle_misses\":" + std::to_string(sum.bundle_misses) +
            "}";
        return true;
    });

    ipc_server_.register_method("world_rule_list", [this](const std::string&, std::string& out_res, std::string&) {
        const auto rules = world_composer_.list_rules();
        std::ostringstream oss;
        oss << "{\"count\":" << rules.size()
            << ",\"mutated_entities\":" << world_composer_.mutated_count()
            << ",\"rules\":[";
        for (size_t i = 0; i < rules.size(); ++i) {
            const auto& r = rules[i];
            oss << (i == 0 ? "" : ",")
                << "{\"id\":" << r.id
                << ",\"action\":" << fc::json::quote(fc::bf1::factory::WorldComposer::action_to_string(r.action))
                << ",\"class\":" << fc::json::quote(r.entity_class)
                << ",\"match_asset\":" << fc::json::quote(r.match_asset)
                << ",\"replace_asset\":" << fc::json::quote(r.replace_asset)
                << ",\"has_bounds\":" << (r.has_bounds ? "true" : "false")
                << "}";
        }
        oss << "]}";
        out_res = oss.str();
        return true;
    });

    ipc_server_.register_method("world_apply_rules", [this](const std::string&, std::string& out_res, std::string& err) {
        if (!world_service_.is_ready() || !engine_tick_pump_.is_active()) {
            err = "WorldService or engine tick pump is not active";
            return false;
        }
        if (!ensure_rtti_catalog()) {
            err = "Failed to initialize RTTI catalog";
            return false;
        }
        fc::bf1::factory::ApplyRulesSummary sum{};
        if (!run_on_engine_thread(
                ipc_server_.engine_queue(),
                [this]() {
                    std::lock_guard<std::mutex> lk(state_mu_);
                    return world_composer_.apply_rules_on_engine_thread(rtti_catalog_);
                },
                5000u,
                true,
                sum,
                err)) {
            return false;
        }
        out_res = "{"
            "\"rules\":" + std::to_string(sum.rules_evaluated) + ","
            "\"matched\":" + std::to_string(sum.entities_matched) + ","
            "\"deleted\":" + std::to_string(sum.entities_deleted) + ","
            "\"replaced\":" + std::to_string(sum.entities_replaced) + ","
            "\"moved\":" + std::to_string(sum.entities_moved) + ","
            "\"collision_disabled\":" + std::to_string(sum.entities_collision_disabled) + ","
            "\"bundle_misses\":" + std::to_string(sum.bundle_misses) +
            "}";
        return true;
    });

    ipc_server_.register_method("world_restore", [this](const std::string& params, std::string& out_res, std::string& err) {
        bool clear_rules = false;
        fc::json::extract_bool_param(params, "clear_rules", clear_rules);
        if (clear_rules) {
            world_composer_.clear_rules();
        }
        uint32_t restored = 0;
        if (world_service_.is_ready() && engine_tick_pump_.is_active()) {
            if (!run_on_engine_thread(
                    ipc_server_.engine_queue(),
                    [this]() {
                        return world_composer_.restore_all_on_engine_thread();
                    },
                    5000u,
                    true,
                    restored,
                    err)) {
                return false;
            }
        }
        out_res = "{\"restored\":" + std::to_string(restored) +
                  ",\"rules_cleared\":" + std::string(clear_rules ? "true" : "false") + "}";
        return true;
    });

    ipc_server_.register_method("camera_status", [this](const std::string&, std::string& out_res, std::string&) {
        const auto st = camera_controller_.get_status();
        char fov_buf[32]{};
        std::snprintf(fov_buf, sizeof(fov_buf), "%.2f", st.override_pose.fov_deg);
        out_res = "{"
            "\"render_hooked\":" + std::string(st.render_hooked ? "true" : "false") + ","
            "\"world_view_hooked\":" + std::string(st.world_view_hooked ? "true" : "false") + ","
            "\"override_active\":" + std::string(st.override_active ? "true" : "false") + ","
            "\"input_suppressed\":" + std::string(st.input_suppressed ? "true" : "false") + ","
            "\"hooked_frames\":" + std::to_string(st.hooked_frames) + ","
            "\"thread_id\":" + std::to_string(st.thread_id) + ","
            "\"override_pos\":" + fmt_vec3(st.override_pose.pos) + ","
            "\"override_forward\":" + fmt_vec3(st.override_pose.forward) + ","
            "\"override_fov_deg\":" + std::string(fov_buf) +
            "}";
        return true;
    });

    ipc_server_.register_method("camera_override", [this](const std::string& params, std::string& out_res, std::string& err) {
        if (!camera_controller_.is_hooked()) {
            err = "GameRenderer frame hook is not active";
            return false;
        }

        FcCameraPose cur{};
        cur.struct_size = static_cast<uint32_t>(sizeof(FcCameraPose));
        cur.abi_version = FC_SDK_ABI_VERSION;
        camera_controller_.get_current_camera_pose(cur);

        double x = cur.pos[0], y = cur.pos[1], z = cur.pos[2];
        double yaw = std::atan2(static_cast<double>(cur.forward[0]), static_cast<double>(-cur.forward[2]));
        double pitch = std::asin(std::clamp(static_cast<double>(cur.forward[1]), -0.999, 0.999));
        double fov = cur.fov_deg > 1.0f ? cur.fov_deg : 70.0;
        fc::json::extract_double_param(params, "x", x);
        fc::json::extract_double_param(params, "y", y);
        fc::json::extract_double_param(params, "z", z);
        fc::json::extract_double_param(params, "yaw", yaw);
        fc::json::extract_double_param(params, "pitch", pitch);
        fc::json::extract_double_param(params, "fov", fov);

        float pos[3] = {static_cast<float>(x), static_cast<float>(y), static_cast<float>(z)};
        FcCameraPose pose{};
        build_pose_from_yaw_pitch(pos, static_cast<float>(yaw), static_cast<float>(pitch), static_cast<float>(fov), pose);
        camera_controller_.set_camera_override(pose);

        bool suppress = false;
        if (fc::json::extract_bool_param(params, "suppress_input", suppress)) {
            camera_controller_.set_input_suppressed(suppress);
        }

        out_res = "{\"override_active\":true,\"pos\":" + fmt_vec3(pose.pos) + "}";
        return true;
    });

    ipc_server_.register_method("camera_clear", [this](const std::string&, std::string& out_res, std::string&) {
        camera_controller_.clear_camera_override();
        camera_controller_.set_input_suppressed(false);
        out_res = "{\"override_active\":false}";
        return true;
    });

    ipc_server_.register_method("list_mods", [this](const std::string&, std::string& out_res, std::string&) {
        std::lock_guard<std::mutex> lk(mods_mu_);
        std::ostringstream oss;
        oss << "{\"count\":" << loaded_mods_.size() << ",\"mods\":[";
        for (size_t i = 0; i < loaded_mods_.size(); ++i) {
            oss << (i == 0 ? "" : ",")
                << "{\"name\":" << fc::json::quote(loaded_mods_[i].name)
                << ",\"closing\":" << (loaded_mods_[i].closing ? "true" : "false")
                << ",\"path\":" << fc::json::quote(fc::pe::wide_to_utf8(loaded_mods_[i].path))
                << "}";
        }
        oss << "]}";
        out_res = oss.str();
        return true;
    });

    // ---- M3 AssetComposer IPC commands ----
    ipc_server_.register_method("asset_list_meshes", [this](const std::string& params, std::string& out_res, std::string& err) {
        if (!asset_composer_.is_ready() || !engine_tick_pump_.is_active()) {
            err = "AssetComposer or engine tick pump not ready";
            return false;
        }
        std::string filter;
        fc::json::extract_string_param(params, "filter", filter);
        double max_d = 100.0;
        fc::json::extract_double_param(params, "max", max_d);
        int64_t max_n = static_cast<int64_t>(max_d);
        if (max_n <= 0 || max_n > 2000) max_n = 100;

        std::vector<fc::bf1::assets::LoadedMeshEntry> meshes;
        if (!run_on_engine_thread(
                ipc_server_.engine_queue(),
                [this, filter, max_n]() {
                    return asset_composer_.list_loaded_meshes_on_engine_thread(filter, static_cast<size_t>(max_n));
                },
                5000u,
                true,
                meshes,
                err)) {
            return false;
        }
        std::ostringstream oss;
        oss << "{\"count\":" << meshes.size() << ",\"meshes\":[";
        for (size_t i = 0; i < meshes.size(); ++i) {
            const auto& m = meshes[i];
            char ms_hex[32]{}, var_hex[32]{}, hash_hex[16]{};
            std::snprintf(ms_hex, sizeof(ms_hex), "0x%llX", static_cast<unsigned long long>(m.mesh_set_va));
            std::snprintf(var_hex, sizeof(var_hex), "0x%llX", static_cast<unsigned long long>(m.variation_va));
            std::snprintf(hash_hex, sizeof(hash_hex), "0x%08X", m.name_hash);
            oss << (i == 0 ? "" : ",")
                << "{\"name\":" << fc::json::quote(m.name)
                << ",\"mesh_set\":" << fc::json::quote(ms_hex)
                << ",\"variation\":" << fc::json::quote(var_hex)
                << ",\"hash\":" << fc::json::quote(hash_hex)
                << ",\"mesh_type\":" << fc::json::quote(fc::bf1::assets::AssetComposer::mesh_type_to_string(m.mesh_type))
                << ",\"bones\":" << m.bone_count
                << ",\"lods\":" << m.lod_count
                << "}";
        }
        oss << "]}";
        out_res = oss.str();
        return true;
    });

    ipc_server_.register_method("asset_inspect_soldier", [this](const std::string&, std::string& out_res, std::string& err) {
        if (!asset_composer_.is_ready() || !engine_tick_pump_.is_active() || !ensure_rtti_catalog()) {
            err = "AssetComposer/RTTI/engine tick pump not ready";
            return false;
        }
        std::pair<bool, fc::bf1::assets::SoldierAssetsSnapshot> inspect_res{};
        if (!run_on_engine_thread(
                ipc_server_.engine_queue(),
                [this]() {
                    fc::bf1::assets::SoldierAssetsSnapshot snap{};
                    std::lock_guard<std::mutex> lk(state_mu_);
                    const bool ok = asset_composer_.inspect_soldier_on_engine_thread(rtti_catalog_, snap);
                    return std::make_pair(ok, std::move(snap));
                },
                5000u,
                true,
                inspect_res,
                err)) {
            return false;
        }
        auto [ok, snap] = std::move(inspect_res);
        if (!ok) {
            err = "No deployed ClientSoldierEntity found";
            return false;
        }
        auto hex = [](uintptr_t v) {
            char b[32]{};
            std::snprintf(b, sizeof(b), "0x%llX", static_cast<unsigned long long>(v));
            return std::string(b);
        };
        std::ostringstream oss;
        oss << "{\"soldier\":" << fc::json::quote(hex(snap.soldier_va))
            << ",\"active_weapon\":" << fc::json::quote(hex(snap.active_weapon_va))
            << ",\"customization\":" << fc::json::quote(hex(snap.customization_va))
            << ",\"part_count\":" << snap.part_count
            << ",\"part_capacity\":" << snap.part_capacity
            << ",\"parts\":[";
        for (size_t i = 0; i < snap.parts.size(); ++i) {
            const auto& p = snap.parts[i];
            oss << (i == 0 ? "" : ",")
                << "{\"index\":" << p.index
                << ",\"asset\":" << fc::json::quote(p.asset_name)
                << ",\"mesh\":" << fc::json::quote(p.mesh_name)
                << ",\"mesh_set\":" << fc::json::quote(hex(p.mesh_set_va))
                << ",\"variation\":" << fc::json::quote(hex(p.variation_va))
                << ",\"mesh_type\":" << fc::json::quote(fc::bf1::assets::AssetComposer::mesh_type_to_string(p.mesh_type))
                << ",\"bones\":" << p.bone_count
                << ",\"handle\":" << p.mesh_handle
                << "}";
        }
        oss << "],\"weapons\":[";
        for (size_t i = 0; i < snap.weapons.size(); ++i) {
            const auto& w = snap.weapons[i];
            oss << (i == 0 ? "" : ",")
                << "{\"va\":" << fc::json::quote(hex(w.weapon_va))
                << ",\"active\":" << (w.is_active ? "true" : "false")
                << ",\"name\":" << fc::json::quote(w.name)
                << ",\"blueprint\":" << fc::json::quote(w.blueprint)
                << ",\"slots_1p\":[";
            for (size_t j = 0; j < w.entries_1p.size(); ++j) {
                const auto& s = w.entries_1p[j];
                oss << (j == 0 ? "" : ",")
                    << "{\"mesh\":" << fc::json::quote(s.mesh_name)
                    << ",\"mesh_set\":" << fc::json::quote(hex(s.mesh_set_0))
                    << ",\"variation\":" << fc::json::quote(hex(s.variation_0))
                    << ",\"bones\":" << s.bone_count
                    << "}";
            }
            oss << "],\"slots_3p\":[";
            for (size_t j = 0; j < w.entries_3p.size(); ++j) {
                const auto& s = w.entries_3p[j];
                oss << (j == 0 ? "" : ",")
                    << "{\"mesh\":" << fc::json::quote(s.mesh_name)
                    << ",\"mesh_set\":" << fc::json::quote(hex(s.mesh_set_0))
                    << ",\"variation\":" << fc::json::quote(hex(s.variation_0))
                    << ",\"bones\":" << s.bone_count
                    << "}";
            }
            oss << "]}";
        }
        oss << "]}";
        out_res = oss.str();
        return true;
    });

    ipc_server_.register_method("asset_replace_weapon", [this](const std::string& params, std::string& out_res, std::string& err) {
        if (!asset_composer_.is_ready() || !engine_tick_pump_.is_active() || !ensure_rtti_catalog()) {
            err = "AssetComposer/RTTI/engine tick pump not ready";
            return false;
        }
        std::string weapon = "active";
        std::string view = "both";
        std::string target;
        bool allow_cross_type = false;
        fc::json::extract_string_param(params, "weapon", weapon);
        fc::json::extract_string_param(params, "view", view);
        if (!fc::json::extract_string_param(params, "target", target) || target.empty()) {
            err = "Missing required string param: target";
            return false;
        }
        fc::json::extract_bool_param(params, "allow_cross_type", allow_cross_type);

        struct WeaponReplaceRes { bool ok = false; uint32_t mutated = 0; std::string resolved; std::string err; } r{};
        if (!run_on_engine_thread(
                ipc_server_.engine_queue(),
                [this, weapon, view, target, allow_cross_type]() {
                    WeaponReplaceRes res{};
                    std::lock_guard<std::mutex> lk(state_mu_);
                    res.ok = asset_composer_.replace_weapon_on_engine_thread(
                        rtti_catalog_, weapon, view, target, allow_cross_type, res.mutated, res.resolved, res.err);
                    return res;
                },
                5000u,
                true,
                r,
                err)) {
            return false;
        }
        if (!r.ok) {
            err = r.err;
            return false;
        }
        out_res = "{\"replaced\":true,\"slots_mutated\":" + std::to_string(r.mutated) +
                  ",\"resolved_mesh\":" + fc::json::quote(r.resolved) + "}";
        return true;
    });

    ipc_server_.register_method("asset_replace_soldier_part", [this](const std::string& params, std::string& out_res, std::string& err) {
        if (!asset_composer_.is_ready() || !engine_tick_pump_.is_active() || !ensure_rtti_catalog()) {
            err = "AssetComposer/RTTI/engine tick pump not ready";
            return false;
        }
        std::string match;
        std::string target;
        int64_t idx64 = -1;
        bool allow_cross_type = false;
        fc::json::extract_string_param(params, "match", match);
        double idx_d = -1.0;
        if (fc::json::extract_double_param(params, "index", idx_d)) {
            idx64 = static_cast<int64_t>(idx_d);
        }
        if (!fc::json::extract_string_param(params, "target", target) || target.empty()) {
            err = "Missing required string param: target";
            return false;
        }
        if (match.empty() && idx64 < 0) {
            err = "Requires match substring or non-negative index";
            return false;
        }
        fc::json::extract_bool_param(params, "allow_cross_type", allow_cross_type);

        struct PartReplaceRes { bool ok = false; uint32_t mutated = 0; std::string resolved; std::string err; } r{};
        if (!run_on_engine_thread(
                ipc_server_.engine_queue(),
                [this, match, idx64, target, allow_cross_type]() {
                    PartReplaceRes res{};
                    std::lock_guard<std::mutex> lk(state_mu_);
                    res.ok = asset_composer_.replace_soldier_part_on_engine_thread(
                        rtti_catalog_, match, static_cast<int32_t>(idx64), target, allow_cross_type, res.mutated, res.resolved, res.err);
                    return res;
                },
                5000u,
                true,
                r,
                err)) {
            return false;
        }
        if (!r.ok) {
            err = r.err;
            return false;
        }
        out_res = "{\"replaced\":true,\"parts_mutated\":" + std::to_string(r.mutated) +
                  ",\"resolved_mesh\":" + fc::json::quote(r.resolved) + "}";
        return true;
    });

    ipc_server_.register_method("asset_add_soldier_part", [this](const std::string& params, std::string& out_res, std::string& err) {
        if (!asset_composer_.is_ready() || !engine_tick_pump_.is_active() || !ensure_rtti_catalog()) {
            err = "AssetComposer/RTTI/engine tick pump not ready";
            return false;
        }
        std::string target;
        bool allow_cross_type = false;
        if (!fc::json::extract_string_param(params, "target", target) || target.empty()) {
            err = "Missing required string param: target";
            return false;
        }
        fc::json::extract_bool_param(params, "allow_cross_type", allow_cross_type);

        struct PartAddRes { bool ok = false; uint32_t idx = 0; std::string resolved; std::string err; } r{};
        if (!run_on_engine_thread(
                ipc_server_.engine_queue(),
                [this, target, allow_cross_type]() {
                    PartAddRes res{};
                    std::lock_guard<std::mutex> lk(state_mu_);
                    res.ok = asset_composer_.add_soldier_part_on_engine_thread(
                        rtti_catalog_, target, allow_cross_type, res.idx, res.resolved, res.err);
                    return res;
                },
                5000u,
                true,
                r,
                err)) {
            return false;
        }
        if (!r.ok) {
            err = r.err;
            return false;
        }
        out_res = "{\"added\":true,\"new_index\":" + std::to_string(r.idx) +
                  ",\"resolved_mesh\":" + fc::json::quote(r.resolved) + "}";
        return true;
    });

    ipc_server_.register_method("asset_restore", [this](const std::string&, std::string& out_res, std::string& err) {
        if (!engine_tick_pump_.is_active()) {
            err = "Engine tick pump not ready";
            return false;
        }
        size_t restored = 0;
        if (!run_on_engine_thread(
                ipc_server_.engine_queue(),
                [this]() {
                    return asset_composer_.restore_all_on_engine_thread();
                },
                5000u,
                true,
                restored,
                err)) {
            return false;
        }
        out_res = "{\"restored\":" + std::to_string(restored) + "}";
        return true;
    });

    // ---- M3-L2 SuperBundle & On-Demand Bundle Loading IPC commands ----
    ipc_server_.register_method("asset_list_superbundles", [this](const std::string& params, std::string& out_res, std::string& err) {
        if (!asset_composer_.is_bundle_loader_ready()) {
            err = "ResourceManager bundle loader not resolved";
            return false;
        }
        std::string filter;
        fc::json::extract_string_param(params, "filter", filter);
        const auto sbs = asset_composer_.list_registered_superbundles(filter);
        std::ostringstream oss;
        oss << "{\"count\":" << sbs.size() << ",\"superbundles\":[";
        for (size_t i = 0; i < sbs.size(); ++i) {
            oss << (i == 0 ? "" : ",") << fc::json::quote(sbs[i]);
        }
        oss << "]}";
        out_res = oss.str();
        return true;
    });

    ipc_server_.register_method("asset_list_mounted_superbundles", [this](const std::string&, std::string& out_res, std::string& err) {
        if (!asset_composer_.is_bundle_loader_ready()) {
            err = "ResourceManager bundle loader not resolved";
            return false;
        }
        const auto sbs = asset_composer_.list_mounted_superbundles();
        std::ostringstream oss;
        oss << "{\"count\":" << sbs.size() << ",\"mounted\":[";
        for (size_t i = 0; i < sbs.size(); ++i) {
            oss << (i == 0 ? "" : ",") << fc::json::quote(sbs[i]);
        }
        oss << "]}";
        out_res = oss.str();
        return true;
    });

    ipc_server_.register_method("asset_mount_superbundle", [this](const std::string& params, std::string& out_res, std::string& err) {
        if (!asset_composer_.is_bundle_loader_ready()) {
            err = "ResourceManager bundle loader not resolved";
            return false;
        }
        std::string name;
        if (!fc::json::extract_string_param(params, "name", name) || name.empty()) {
            err = "Missing required string param: name";
            return false;
        }
        if (!asset_composer_.mount_superbundle(name, err)) {
            return false;
        }
        out_res = "{\"mounted\":true,\"name\":" + fc::json::quote(name) + "}";
        return true;
    });

    ipc_server_.register_method("asset_load_bundle", [this](const std::string& params, std::string& out_res, std::string& err) {
        if (!asset_composer_.is_bundle_loader_ready()) {
            err = "ResourceManager bundle loader not resolved";
            return false;
        }
        std::string bundle;
        if (!fc::json::extract_string_param(params, "bundle", bundle) || bundle.empty()) {
            err = "Missing required string param: bundle";
            return false;
        }
        double comp_d = 3.0; // Default to Comp[3] ("Game") which owns the level heap allocator
        fc::json::extract_double_param(params, "compartment", comp_d);
        double timeout_d = 15000.0;
        fc::json::extract_double_param(params, "timeout_ms", timeout_d);
        if (timeout_d < 500.0 || timeout_d > 60000.0) timeout_d = 15000.0;
        bool allow_level_bundle = false;
        fc::json::extract_bool_param(params, "allow_level_bundle", allow_level_bundle);

        uint32_t ticket = 0;
        bool completed = false;
        if (!asset_composer_.load_bundle_blocking(
                bundle,
                static_cast<uint16_t>(comp_d),
                static_cast<uint32_t>(timeout_d),
                allow_level_bundle,
                ticket,
                completed,
                err)) {
            return false;
        }
        out_res = "{\"loaded\":true,\"completed\":" + std::string(completed ? "true" : "false") +
                  ",\"ticket\":" + std::to_string(ticket) +
                  ",\"bundle\":" + fc::json::quote(bundle) + "}";
        return true;
    });

    ipc_server_.register_method("asset_rule_add", [this](const std::string& params, std::string& out_res, std::string& err) {
        std::string kind_str;
        fc::bf1::assets::AssetRuleKind kind{};
        if (!fc::json::extract_string_param(params, "kind", kind_str) ||
            !fc::bf1::assets::AssetComposer::parse_rule_kind(kind_str, kind)) {
            err = "Invalid kind (expected: replace_weapon | replace_soldier_part | add_soldier_part)";
            return false;
        }
        fc::bf1::assets::AssetRule rule{};
        rule.kind = kind;
        fc::json::extract_string_param(params, "match", rule.match);
        fc::json::extract_string_param(params, "view", rule.view);
        if (rule.view.empty()) rule.view = "both";
        if (!fc::json::extract_string_param(params, "target", rule.target_mesh) || rule.target_mesh.empty()) {
            err = "Missing required string param: target";
            return false;
        }
        double idx_d = -1.0;
        if (fc::json::extract_double_param(params, "index", idx_d)) {
            rule.part_index = static_cast<int32_t>(idx_d);
        }
        fc::json::extract_bool_param(params, "allow_cross_type", rule.allow_cross_type);
        const uint64_t rule_id = asset_composer_.add_rule(std::move(rule));

        bool apply_now = true;
        fc::json::extract_bool_param(params, "apply_now", apply_now);
        fc::bf1::assets::AssetApplySummary sum{};
        if (apply_now && asset_composer_.is_ready() && engine_tick_pump_.is_active() && ensure_rtti_catalog()) {
            if (!run_on_engine_thread(
                    ipc_server_.engine_queue(),
                    [this]() {
                        std::lock_guard<std::mutex> lk(state_mu_);
                        return asset_composer_.apply_rules_on_engine_thread(rtti_catalog_);
                    },
                    5000u,
                    true,
                    sum,
                    err)) {
                return false;
            }
        }
        out_res = "{\"rule_id\":" + std::to_string(rule_id) +
                  ",\"weapons_replaced\":" + std::to_string(sum.weapons_replaced) +
                  ",\"parts_replaced\":" + std::to_string(sum.parts_replaced) +
                  ",\"parts_added\":" + std::to_string(sum.parts_added) +
                  ",\"target_misses\":" + std::to_string(sum.target_misses) + "}";
        return true;
    });

    ipc_server_.register_method("asset_rule_list", [this](const std::string&, std::string& out_res, std::string&) {
        const auto rules = asset_composer_.list_rules();
        std::ostringstream oss;
        oss << "{\"count\":" << rules.size()
            << ",\"mutated\":" << asset_composer_.mutated_count()
            << ",\"rules\":[";
        for (size_t i = 0; i < rules.size(); ++i) {
            const auto& r = rules[i];
            oss << (i == 0 ? "" : ",")
                << "{\"id\":" << r.id
                << ",\"kind\":" << fc::json::quote(fc::bf1::assets::AssetComposer::rule_kind_to_string(r.kind))
                << ",\"match\":" << fc::json::quote(r.match)
                << ",\"view\":" << fc::json::quote(r.view)
                << ",\"target\":" << fc::json::quote(r.target_mesh)
                << "}";
        }
        oss << "]}";
        out_res = oss.str();
        return true;
    });

    ipc_server_.register_method("asset_rule_clear", [this](const std::string&, std::string& out_res, std::string&) {
        asset_composer_.clear_rules();
        out_res = "{\"cleared\":true}";
        return true;
    });

    ipc_server_.register_method("asset_apply_rules", [this](const std::string&, std::string& out_res, std::string& err) {
        if (!asset_composer_.is_ready() || !engine_tick_pump_.is_active() || !ensure_rtti_catalog()) {
            err = "AssetComposer/RTTI/engine tick pump not ready";
            return false;
        }
        fc::bf1::assets::AssetApplySummary sum{};
        if (!run_on_engine_thread(
                ipc_server_.engine_queue(),
                [this]() {
                    std::lock_guard<std::mutex> lk(state_mu_);
                    return asset_composer_.apply_rules_on_engine_thread(rtti_catalog_);
                },
                5000u,
                true,
                sum,
                err)) {
            return false;
        }
        out_res = "{\"weapons_replaced\":" + std::to_string(sum.weapons_replaced) +
                  ",\"parts_replaced\":" + std::to_string(sum.parts_replaced) +
                  ",\"parts_added\":" + std::to_string(sum.parts_added) +
                  ",\"target_misses\":" + std::to_string(sum.target_misses) + "}";
        return true;
    });

    ipc_server_.register_method("list_settings", [this](const std::string& params, std::string& out_res, std::string& err) {
        if (!settings_service_.is_ready()) {
            err = "SettingsManager not initialized";
            return false;
        }
        if (!ensure_rtti_catalog()) {
            err = "RTTI catalog not initialized";
            return false;
        }
        std::string filter;
        fc::json::extract_string_param(params, "filter", filter);
        const std::string filter_low = to_lower_ascii(filter);

        std::vector<fc::bf1::settings::SettingsInstanceEntry> entries;
        {
            std::lock_guard<std::mutex> lk(state_mu_);
            if (!settings_service_.list_settings(rtti_catalog_, entries)) {
                err = "failed to enumerate live SystemSettings";
                return false;
            }
        }

        std::ostringstream oss;
        oss << "{\"settings_manager_rva\":" << fc::json::hex_u64(settings_service_.settings_manager_ptr_rva())
            << ",\"settings_manager_va\":" << fc::json::hex_u64(settings_service_.settings_manager_instance())
            << ",\"total\":" << entries.size()
            << ",\"items\":[";
        bool first = true;
        for (const auto& e : entries) {
            if (!filter_low.empty() && to_lower_ascii(e.type_name).find(filter_low) == std::string::npos) {
                continue;
            }
            if (!first) oss << ",";
            first = false;
            oss << "{\"name\":" << fc::json::quote(e.type_name)
                << ",\"instance_va\":" << fc::json::hex_u64(e.instance_va)
                << ",\"size\":" << e.total_size
                << ",\"fields\":" << e.field_count << "}";
        }
        oss << "]}";
        out_res = oss.str();
        return true;
    });

    ipc_server_.register_method("inspect_settings", [this](const std::string& params, std::string& out_res, std::string& err) {
        std::string name;
        if (!fc::json::extract_string_param(params, "name", name) || name.empty()) {
            err = "missing required parameter: name";
            return false;
        }
        if (!ensure_rtti_catalog()) {
            err = "RTTI catalog not initialized";
            return false;
        }
        std::lock_guard<std::mutex> lk(state_mu_);
        return settings_service_.inspect_settings_json(rtti_catalog_, name, out_res, err);
    });

    ipc_server_.register_method("request_exit", [this](const std::string&, std::string& out_res, std::string& err) {
        if (request_server_exit() != FC_OK) {
            err = "Dedicated exit request unavailable";
            return false;
        }
        out_res = "{\"exiting\":true,\"method\":\"gameloop\"}";
        return true;
    });

    ipc_server_.register_method("unload", [this](const std::string&, std::string& out_res, std::string& err) {
        if (request_async_unload() != FC_OK) {
            err = dedicated_bootstrap_.active() ? "Dedicated requires process exit" :
                  raw_mod_code_published_.load() ? "Native mod hooks require a game restart" : "Cannot start controlled unload";
            return false;
        }
        out_res = "{\"unloading\":true}";
        return true;
    });
}

bool RuntimeHost::shutdown_internal() {
    if (shutting_down_.exchange(true, std::memory_order_acq_rel)) {
        return false;
    }

    fc::log::info("runtime", "shutting down fc_runtime");
    ipc_server_.stop();

    // 0. Restore any live WorldComposer/AssetComposer mutations on the engine thread while tick pump is active.
    if ((world_composer_.mutated_count() > 0 || asset_composer_.mutated_count() > 0) && engine_tick_pump_.is_active()) {
        auto fut = ipc_server_.engine_queue().enqueue([this]() {
            asset_composer_.restore_all_on_engine_thread();
            return world_composer_.restore_all_on_engine_thread();
        }, 2000u, true);
        if (fut.wait_for(std::chrono::seconds(2)) != std::future_status::ready ||
            fut.get().status != ipc::EngineTaskStatus::Completed) {
            fc::log::warn("runtime", "Scene restore did not complete before unload");
        }
    }

    if (composer_tick_cb_id_ != 0) {
        engine_tick_pump_.unregister_tick_callback(composer_tick_cb_id_);
        composer_tick_cb_id_ = 0;
    }

    // 1. Notify all loaded C-ABI mods to clean up callbacks/overrides in reverse load order.
    //    Prefer running fc_mod_shutdown on the engine thread while the tick pump is active;
    //    never invoke it concurrently on the shutdown thread while engine hooks are still ticking.
    std::vector<LoadedMod> mods_to_free;
    {
        std::lock_guard<std::mutex> lk(mods_mu_);
        mods_to_free.swap(loaded_mods_);
    }
    std::vector<size_t> deferred_shutdown_indices;
    for (size_t ri = mods_to_free.size(); ri > 0; --ri) {
        const size_t idx = ri - 1;
        auto& mod = mods_to_free[idx];
        retire_callbacks(mod.handle, mod.owner);
        bool shutdown_ran = false;
        if (mod.shutdown_fn) {
            if (engine_tick_pump_.is_active()) {
                bool done = false;
                std::string task_err;
                shutdown_ran = run_on_engine_thread(
                    ipc_server_.engine_queue(),
                    [fn = mod.shutdown_fn]() {
                        try { fn(); }
                        catch (...) { fc::log::error("modhost", "Mod shutdown threw"); }
                        return true;
                    },
                    2000u,
                    false,
                    done,
                    task_err);
                if (!shutdown_ran) {
                    deferred_shutdown_indices.push_back(idx);
                }
            } else {
                deferred_shutdown_indices.push_back(idx);
            }
        }
        if (shutdown_ran || !mod.shutdown_fn) {
            const std::string eid = mod.manifest_id.empty() ? mod.name : mod.manifest_id;
            ipc_server_.unregister_all_mod_methods(eid);
            resource_registry_.rollback_mod(eid);
        }
    }

    // 2. Unhook render/camera hooks first, then engine tick pump (drains in-flight & fails pending tasks).
    camera_controller_.shutdown();
    engine_tick_pump_.shutdown();

    // 2b. Now that zero engine/render hooks can invoke mod code, finish any deferred mod shutdowns safely.
    for (size_t idx : deferred_shutdown_indices) {
        auto& mod = mods_to_free[idx];
        if (mod.shutdown_fn) {
            try { mod.shutdown_fn(); } catch (...) { fc::log::error("modhost", "Mod shutdown threw"); }
        }
        const std::string eid = mod.manifest_id.empty() ? mod.name : mod.manifest_id;
        ipc_server_.unregister_all_mod_methods(eid);
        resource_registry_.rollback_mod(eid);
    }

    // 2c. Unhook Stage 0 offline bootstrap & centralized mod inline hooks before FreeLibrary.
    offline_bootstrap_.shutdown(inline_hooks_);
    if (!dedicated_bootstrap_.shutdown() || !inline_hooks_.shutdown()) {
        fc::log::error("runtime", "Hook restore failed; keeping runtime mapped until process exit");
        return false;
    }
    resource_registry_.clear();

    // 3. Unmap mod DLLs in reverse order now that zero engine hooks can call into them.
    for (auto it = mods_to_free.rbegin(); it != mods_to_free.rend(); ++it) {
        if (it->handle) {
            FreeLibrary(it->handle);
            fc::log::info("modhost", "unloaded C-ABI mod on shutdown", {{"name", it->name}});
        }
    }

    {
        std::lock_guard<std::mutex> asset_lock(asset_mu_);
        std::lock_guard lock(mods_mu_);
        asset_read_lease_.release();
        state_lease_.release();
        verified_asset_paths_.clear();
    }
    settings_service_.shutdown();
    asset_composer_.shutdown();
    world_composer_.shutdown();
    world_service_.shutdown();
    hook_hub_.shutdown();
    fc::log::info("runtime", "fc_runtime shutdown complete");
    {
        std::lock_guard lock(state_mu_);
        rtti_catalog_ = {};
    }
    {
        std::lock_guard lock(mods_mu_);
        mod_resolution_ = {};
        manifest_records_.clear();
        manifest_fingerprints_.clear();
        manifest_dirs_.clear();
        manifest_dll_paths_.clear();
        manifest_rule_paths_.clear();
        required_by_mod_.clear();
        world_rule_ids_.clear();
        asset_rule_ids_.clear();
    }
    fc::log::Logger::instance().shutdown();
    return true;
}

FcResult RuntimeHost::get_runtime_info(FcRuntimeInfo* out_info) {
    if (!out_info) return FC_ERR_INVALID_ARG;
    if (out_info->struct_size < sizeof(FcRuntimeInfo)) return FC_ERR_BUFFER_TOO_SMALL;
    if (!is_supported_abi_version(out_info->abi_version)) {
        return FC_ERR_ABI_MISMATCH;
    }

    const auto tick_st = engine_tick_pump_.get_status();
    const auto cam_st = camera_controller_.get_status();

    std::lock_guard<std::mutex> lk(state_mu_);
    out_info->struct_size = static_cast<uint32_t>(sizeof(FcRuntimeInfo));
    out_info->abi_version = FC_SDK_ABI_VERSION;
    out_info->pid = GetCurrentProcessId();
    out_info->rtti_type_count = static_cast<uint32_t>(rtti_catalog_.types.size());
    out_info->module_base = host_fingerprint_.image_base;
    out_info->module_size = host_fingerprint_.size_of_image;
    out_info->ipc_running = ipc_server_.is_running() ? 1u : 0u;
    std::snprintf(out_info->version, sizeof(out_info->version), "%s", kRuntimeVersion);
    std::snprintf(out_info->host_build, sizeof(out_info->host_build), "%s",
                  host_build_.empty() ? fc::conflict::kDefaultHostBuild : host_build_.c_str());
    std::snprintf(out_info->host_profile, sizeof(out_info->host_profile), "%s",
                  host_profile_.empty() ? fc::conflict::kDefaultHostProfile : host_profile_.c_str());
    std::snprintf(out_info->runtime_profile, sizeof(out_info->runtime_profile), "%s",
                  runtime_profile_.empty() ? fc::conflict::kDefaultRuntimeProfile : runtime_profile_.c_str());
    std::snprintf(out_info->instance_id, sizeof(out_info->instance_id), "%s", instance_id_.c_str());
    out_info->render_ready = cam_st.render_hooked ? 1u : 0u;
    out_info->engine_ready = engine_ready_qpc_.load(std::memory_order_acquire) != 0 ? 1u : 0u;
    out_info->mods_ready = mods_ready_qpc_.load(std::memory_order_acquire) != 0 ? 1u : 0u;
    if (!tick_st.active) {
        out_info->tick_source = static_cast<uint32_t>(FC_TICK_SOURCE_NONE);
    } else if (tick_st.synthetic) {
        out_info->tick_source = static_cast<uint32_t>(FC_TICK_SOURCE_SYNTHETIC);
    } else {
        out_info->tick_source = static_cast<uint32_t>(FC_TICK_SOURCE_ENGINE);
    }
    out_info->pending_engine_tasks = static_cast<uint32_t>(tick_st.queue_stats.pending_count);
    out_info->reserved0 = 0u;
    return FC_OK;
}

FcResult RuntimeHost::request_async_unload() {
    std::lock_guard guard(hook_admission_mu_);
    if (dedicated_bootstrap_.active() || raw_mod_code_published_.load()) return FC_ERR_UNSUPPORTED;
    if (unload_requested_.exchange(true, std::memory_order_acq_rel)) {
        return FC_OK;
    }
    HANDLE hThread = CreateThread(nullptr, 0, &RuntimeHost::unload_thread_proc, this, 0, nullptr);
    if (!hThread) {
        unload_requested_.store(false, std::memory_order_release);
        return FC_ERR_INTERNAL;
    }
    CloseHandle(hThread);
    return FC_OK;
}

FcResult RuntimeHost::request_server_exit() noexcept {
    if (runtime_profile_ != "server" || !engine_tick_pump_.is_active()) return FC_ERR_UNSUPPORTED;
    try {
        if (!core::ExitIntent::notify_supervisor()) return FC_ERR_IO;
        engine_tick_pump_.request_host_exit();
        return FC_OK;
    } catch (...) { return FC_ERR_INTERNAL; }
}

} // namespace fc

extern "C" {

FC_API FcResult fc_runtime_request_exit(void) {
    return fc::RuntimeHost::instance().request_server_exit();
}

FC_API FcResult fc_runtime_get_info(FcRuntimeInfo* out_info) {
    return fc::RuntimeHost::instance().get_runtime_info(out_info);
}

FC_API FcResult fc_runtime_request_unload(void) {
    return fc::RuntimeHost::instance().request_async_unload();
}

} // extern "C"
