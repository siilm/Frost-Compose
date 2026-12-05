#include "runtime_host.hpp"

#include "core/json_mini.hpp"
#include "core/log.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <sstream>

namespace fc {

namespace {
constexpr const char* kRuntimeVersion = "0.1.0-m1";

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

FcResult host_get_camera_pose(FcCameraPose* out_pose) {
    if (!out_pose) return FC_ERR_INVALID_ARG;
    if (out_pose->struct_size < sizeof(FcCameraPose)) return FC_ERR_BUFFER_TOO_SMALL;
    if (out_pose->abi_version != 0 && out_pose->abi_version != FC_SDK_ABI_VERSION) {
        return FC_ERR_ABI_MISMATCH;
    }
    return RuntimeHost::instance().camera_controller().get_current_camera_pose(*out_pose)
        ? FC_OK : FC_ERR_NOT_INITIALIZED;
}

FcResult host_set_camera_override(const FcCameraPose* pose) {
    if (!pose) return FC_ERR_INVALID_ARG;
    if (pose->struct_size < sizeof(FcCameraPose)) return FC_ERR_BUFFER_TOO_SMALL;
    if (pose->abi_version != 0 && pose->abi_version != FC_SDK_ABI_VERSION) {
        return FC_ERR_ABI_MISMATCH;
    }
    return RuntimeHost::instance().camera_controller().set_camera_override(*pose)
        ? FC_OK : FC_ERR_INVALID_ARG;
}

FcResult host_clear_camera_override(void) {
    RuntimeHost::instance().camera_controller().clear_camera_override();
    return FC_OK;
}

FcResult host_set_input_suppressed(uint32_t suppressed) {
    RuntimeHost::instance().camera_controller().set_input_suppressed(suppressed != 0);
    return FC_OK;
}

uint32_t host_is_camera_override_active(void) {
    return RuntimeHost::instance().camera_controller().is_override_active() ? 1u : 0u;
}

uint64_t host_register_frame_callback(FcFrameCallback fn, void* user_data) {
    return RuntimeHost::instance().camera_controller().register_frame_callback(fn, user_data);
}

FcResult host_unregister_frame_callback(uint64_t callback_id) {
    return RuntimeHost::instance().camera_controller().unregister_frame_callback(callback_id)
        ? FC_OK : FC_ERR_NOT_FOUND;
}

} // namespace

RuntimeHost& RuntimeHost::instance() {
    static RuntimeHost inst;
    return inst;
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
    HANDLE hThread = CreateThread(nullptr, 0, &RuntimeHost::init_thread_proc, this, 0, nullptr);
    if (hThread) {
        CloseHandle(hThread);
    }
}

void RuntimeHost::on_dll_detach() {
    shutdown_internal();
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
    self->shutdown_internal();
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
    const std::wstring log_path = (std::filesystem::path(runtime_dir_) / L"logs" / L"fc_runtime.log").wstring();
    fc::log::Logger::instance().init(log_path, true, fc::log::Level::Debug);

    fc::log::info("runtime", "fc_runtime attached", {
        {"version", kRuntimeVersion},
        {"pid", std::to_string(GetCurrentProcessId())},
        {"dir", fc::pe::wide_to_utf8(runtime_dir_)}
    });

    fc::pe::ModuleFingerprint fp{};
    if (fc::pe::inspect_module(GetModuleHandleW(nullptr), fp, true)) {
        char stamp_hex[16]{};
        std::snprintf(stamp_hex, sizeof(stamp_hex), "0x%08X", fp.time_date_stamp);
        char base_hex[32]{};
        std::snprintf(base_hex, sizeof(base_hex), "0x%llX", static_cast<unsigned long long>(fp.image_base));
        fc::log::info("runtime", "host module fingerprinted", {
            {"module", fp.module_name},
            {"size", std::to_string(fp.file_size)},
            {"sha256", fp.sha256_hex},
            {"timestamp", stamp_hex},
            {"base", base_hex},
            {"sections", std::to_string(fp.sections.size())}
        });
        std::lock_guard<std::mutex> lk(state_mu_);
        host_fingerprint_ = std::move(fp);
    }

    init_host_api();

    // M1: Resolve BF1 world/renderer singletons and install GameRenderer frame hook (fail-closed on non-BF1 hosts).
    fc::pe::ModuleFingerprint fp_copy;
    {
        std::lock_guard<std::mutex> lk(state_mu_);
        fp_copy = host_fingerprint_;
    }
    if (world_service_.init(fp_copy)) {
        if (camera_controller_.init(fp_copy, &world_service_, &ipc_server_.engine_queue())) {
            load_local_mods_if_present();
        }
    }

    register_ipc_methods();
    ipc_server_.start(fc::ipc::kDefaultPipeName);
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
}

bool RuntimeHost::load_mod(const std::wstring& path, std::string& out_name, std::string& out_err) {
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
        reinterpret_cast<uintptr_t>(GetProcAddress(hMod, "fc_mod_init")));
    auto shutdown_fn = reinterpret_cast<FcModShutdownFn>(
        reinterpret_cast<uintptr_t>(GetProcAddress(hMod, "fc_mod_shutdown")));

    if (!init_fn || !shutdown_fn) {
        FreeLibrary(hMod);
        out_err = "Mod DLL missing required C-ABI exports (fc_mod_init / fc_mod_shutdown)";
        return false;
    }

    const FcResult res = init_fn(&host_api_);
    if (res != FC_OK) {
        FreeLibrary(hMod);
        out_err = "fc_mod_init returned error code " + std::to_string(static_cast<int>(res));
        return false;
    }

    {
        std::lock_guard<std::mutex> lk(mods_mu_);
        loaded_mods_.push_back(LoadedMod{mod_name, p.wstring(), hMod, shutdown_fn});
    }

    out_name = mod_name;
    fc::log::info("modhost", "loaded C-ABI mod", {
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
                target = *it;
                loaded_mods_.erase(it);
                found = true;
                break;
            }
        }
    }

    if (!found) {
        out_err = "Loaded mod not found: " + name;
        return false;
    }

    // Run fc_mod_shutdown on the engine thread if the frame hook is active so no frame callback
    // can be executing concurrently when FreeLibrary unmaps the mod DLL.
    if (target.shutdown_fn) {
        if (camera_controller_.is_hooked()) {
            auto fut = ipc_server_.engine_queue().enqueue([fn = target.shutdown_fn]() {
                fn();
                return true;
            });
            if (fut.wait_for(std::chrono::seconds(3)) != std::future_status::ready) {
                target.shutdown_fn();
            }
        } else {
            target.shutdown_fn();
        }
    }

    if (target.handle) {
        FreeLibrary(target.handle);
    }

    fc::log::info("modhost", "unloaded C-ABI mod", {{"name", target.name}});
    return true;
}

void RuntimeHost::load_local_mods_if_present() {
    std::error_code ec;
    const std::filesystem::path local_dir =
        std::filesystem::path(runtime_dir_) / L".." / L"tools" / L"local" / L"local_mods";
    if (!std::filesystem::exists(local_dir, ec) || !std::filesystem::is_directory(local_dir, ec)) {
        return;
    }

    std::vector<std::filesystem::path> dlls;
    for (const auto& entry : std::filesystem::directory_iterator(local_dir, ec)) {
        if (!entry.is_regular_file(ec)) continue;
        const std::string ext = to_lower_ascii(fc::pe::wide_to_utf8(entry.path().extension().wstring()));
        if (ext == ".dll") {
            dlls.push_back(entry.path());
        }
    }
    std::sort(dlls.begin(), dlls.end());

    for (const auto& dll : dlls) {
        std::string loaded_name;
        std::string err;
        if (!load_mod(dll.wstring(), loaded_name, err)) {
            fc::log::warn("modhost", "failed to auto-load local mod", {
                {"path", fc::pe::wide_to_utf8(dll.wstring())},
                {"error", err}
            });
        }
    }
}

void RuntimeHost::register_ipc_methods() {
    ipc_server_.register_method("ping", [](const std::string&, std::string& out_res, std::string&) {
        out_res = "{\"pong\":true,\"version\":" + fc::json::quote(kRuntimeVersion) +
                  ",\"pid\":" + std::to_string(GetCurrentProcessId()) + "}";
        return true;
    });

    ipc_server_.register_method("status", [this](const std::string&, std::string& out_res, std::string&) {
        std::lock_guard<std::mutex> lk(state_mu_);
        out_res = "{"
            "\"version\":" + fc::json::quote(kRuntimeVersion) + ","
            "\"pid\":" + std::to_string(GetCurrentProcessId()) + ","
            "\"module\":" + fc::json::quote(host_fingerprint_.module_name) + ","
            "\"module_path\":" + fc::json::quote(host_fingerprint_.file_path_utf8) + ","
            "\"file_size\":" + std::to_string(host_fingerprint_.file_size) + ","
            "\"sha256\":" + fc::json::quote(host_fingerprint_.sha256_hex) + ","
            "\"time_date_stamp\":" + fc::json::hex_u64(host_fingerprint_.time_date_stamp) + ","
            "\"image_base\":" + fc::json::hex_u64(host_fingerprint_.image_base) + ","
            "\"size_of_image\":" + fc::json::hex_u64(host_fingerprint_.size_of_image) + ","
            "\"active_hooks\":" + std::to_string(hook_hub_.active_target_count()) + ","
            "\"rtti_probed\":" + std::string(rtti_probed_ ? "true" : "false") + ","
            "\"rtti_type_count\":" + std::to_string(rtti_catalog_.types.size()) + ","
            "\"first_type_info_ptr_rva\":" + fc::json::hex_u64(rtti_catalog_.discovery.first_type_info_ptr_rva) + ","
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

        std::wstring out_wpath = custom_path.empty()
            ? (std::filesystem::path(runtime_dir_) / L"dumps" / L"bf1_typeinfo.json").wstring()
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
        char fov_buf[32]{};
        std::snprintf(fov_buf, sizeof(fov_buf), "%.4f", ws.camera.fov_y_rad * 57.2957795f);

        out_res = "{"
            "\"ready\":" + std::string(ws.singletons_resolved ? "true" : "false") + ","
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
        if (!world_service_.is_ready() || !camera_controller_.is_hooked()) {
            err = "WorldService or engine frame hook is not active";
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

        // Enqueue strictly on engine thread!
        auto fut = ipc_server_.engine_queue().enqueue([this, class_name, max_n]() {
            std::lock_guard<std::mutex> lk(state_mu_);
            return world_service_.enumerate_entities_on_engine_thread(rtti_catalog_, class_name, max_n);
        });

        if (fut.wait_for(std::chrono::seconds(3)) != std::future_status::ready) {
            err = "Timed out waiting for engine frame tick to drain entity query";
            return false;
        }

        const auto entities = fut.get();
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
        if (!world_service_.is_ready() || !camera_controller_.is_hooked()) {
            err = "WorldService or engine frame hook is not active";
            return false;
        }

        double max_dist = 500.0;
        double flags_d = 16.0;
        fc::json::extract_double_param(params, "max_distance", max_dist);
        fc::json::extract_double_param(params, "flags", flags_d);

        auto fut = ipc_server_.engine_queue().enqueue([this, max_dist, flags_d]() {
            return world_service_.raycast_from_camera_on_engine_thread(
                static_cast<float>(max_dist), static_cast<int32_t>(flags_d));
        });

        if (fut.wait_for(std::chrono::seconds(3)) != std::future_status::ready) {
            err = "Timed out waiting for engine frame tick to execute PhysicsRayQuery";
            return false;
        }

        const auto rc = fut.get();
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
                << ",\"path\":" << fc::json::quote(fc::pe::wide_to_utf8(loaded_mods_[i].path))
                << "}";
        }
        oss << "]}";
        out_res = oss.str();
        return true;
    });

    ipc_server_.register_method("load_mod", [this](const std::string& params, std::string& out_res, std::string& err) {
        std::string path_utf8;
        if (!fc::json::extract_string_param(params, "path", path_utf8) || path_utf8.empty()) {
            err = "Missing required string param: path";
            return false;
        }
        std::string loaded_name;
        if (!load_mod(fc::pe::utf8_to_wide(path_utf8), loaded_name, err)) {
            return false;
        }
        out_res = "{\"loaded\":true,\"name\":" + fc::json::quote(loaded_name) + "}";
        return true;
    });

    ipc_server_.register_method("unload_mod", [this](const std::string& params, std::string& out_res, std::string& err) {
        std::string name;
        if (!fc::json::extract_string_param(params, "name", name) || name.empty()) {
            err = "Missing required string param: name";
            return false;
        }
        if (!unload_mod(name, err)) {
            return false;
        }
        out_res = "{\"unloaded\":true,\"name\":" + fc::json::quote(name) + "}";
        return true;
    });

    ipc_server_.register_method("unload", [this](const std::string&, std::string& out_res, std::string&) {
        request_async_unload();
        out_res = "{\"unloading\":true}";
        return true;
    });
}

void RuntimeHost::shutdown_internal() {
    if (shutting_down_.exchange(true, std::memory_order_acq_rel)) {
        return;
    }

    fc::log::info("runtime", "shutting down fc_runtime");
    ipc_server_.stop();

    // 1. Notify all loaded C-ABI mods to clean up callbacks/overrides in reverse load order.
    std::vector<LoadedMod> mods_to_free;
    {
        std::lock_guard<std::mutex> lk(mods_mu_);
        mods_to_free.swap(loaded_mods_);
    }
    for (auto it = mods_to_free.rbegin(); it != mods_to_free.rend(); ++it) {
        if (it->shutdown_fn) {
            it->shutdown_fn();
        }
    }

    // 2. Unhook engine hooks and drain any in-flight engine-thread callbacks before FreeLibrary.
    camera_controller_.shutdown();

    // 3. Unmap mod DLLs in reverse order now that zero engine hooks can call into them.
    for (auto it = mods_to_free.rbegin(); it != mods_to_free.rend(); ++it) {
        if (it->handle) {
            FreeLibrary(it->handle);
            fc::log::info("modhost", "unloaded C-ABI mod on shutdown", {{"name", it->name}});
        }
    }

    world_service_.shutdown();
    hook_hub_.shutdown();
    fc::log::info("runtime", "fc_runtime shutdown complete");
    fc::log::Logger::instance().shutdown();
}

FcResult RuntimeHost::get_runtime_info(FcRuntimeInfo* out_info) {
    if (!out_info) return FC_ERR_INVALID_ARG;
    if (out_info->struct_size < sizeof(FcRuntimeInfo)) return FC_ERR_BUFFER_TOO_SMALL;
    if (out_info->abi_version != 0 && out_info->abi_version != FC_SDK_ABI_VERSION) {
        return FC_ERR_ABI_MISMATCH;
    }

    std::lock_guard<std::mutex> lk(state_mu_);
    out_info->struct_size = static_cast<uint32_t>(sizeof(FcRuntimeInfo));
    out_info->abi_version = FC_SDK_ABI_VERSION;
    out_info->pid = GetCurrentProcessId();
    out_info->rtti_type_count = static_cast<uint32_t>(rtti_catalog_.types.size());
    out_info->module_base = host_fingerprint_.image_base;
    out_info->module_size = host_fingerprint_.size_of_image;
    out_info->ipc_running = ipc_server_.is_running() ? 1u : 0u;
    std::snprintf(out_info->version, sizeof(out_info->version), "%s", kRuntimeVersion);
    return FC_OK;
}

FcResult RuntimeHost::request_async_unload() {
    if (unload_requested_.exchange(true, std::memory_order_acq_rel)) {
        return FC_OK;
    }
    HANDLE hThread = CreateThread(nullptr, 0, &RuntimeHost::unload_thread_proc, this, 0, nullptr);
    if (!hThread) {
        return FC_ERR_INTERNAL;
    }
    CloseHandle(hThread);
    return FC_OK;
}

} // namespace fc

extern "C" {

FC_API FcResult fc_runtime_get_info(FcRuntimeInfo* out_info) {
    return fc::RuntimeHost::instance().get_runtime_info(out_info);
}

FC_API FcResult fc_runtime_request_unload(void) {
    return fc::RuntimeHost::instance().request_async_unload();
}

} // extern "C"
