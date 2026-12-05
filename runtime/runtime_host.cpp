#include "runtime_host.hpp"

#include "core/json_mini.hpp"
#include "core/log.hpp"

#include <cstdio>
#include <cstring>
#include <filesystem>

namespace fc {

namespace {
constexpr const char* kRuntimeVersion = "0.1.0-m0";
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

    register_ipc_methods();
    ipc_server_.start(fc::ipc::kDefaultPipeName);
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
