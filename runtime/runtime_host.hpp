#pragma once

#include "bf1/typeinfo/typeinfo_scanner.hpp"
#include "core/hook_hub.hpp"
#include "core/ipc_server.hpp"
#include "core/pe_info.hpp"
#include "sdk/fc_sdk.h"

#include <windows.h>

#include <atomic>
#include <mutex>
#include <string>

namespace fc {

class RuntimeHost {
public:
    static RuntimeHost& instance();

    void on_dll_attach(HMODULE self_module);
    void on_dll_detach();

    FcResult get_runtime_info(FcRuntimeInfo* out_info);
    FcResult request_async_unload();

private:
    RuntimeHost() = default;
    ~RuntimeHost() = default;

    static DWORD WINAPI init_thread_proc(LPVOID param);
    static DWORD WINAPI unload_thread_proc(LPVOID param);

    void initialize_worker();
    void shutdown_internal();
    void register_ipc_methods();

    std::wstring resolve_runtime_dir() const;

    HMODULE                     self_module_ = nullptr;
    std::wstring                runtime_dir_;
    std::atomic<bool>           initialized_{false};
    std::atomic<bool>           shutting_down_{false};
    std::atomic<bool>           unload_requested_{false};

    mutable std::mutex          state_mu_;
    fc::pe::ModuleFingerprint   host_fingerprint_;
    fc::bf1::rtti::TypeInfoCatalog rtti_catalog_;
    bool                        rtti_probed_ = false;

    fc::hook::HookHub           hook_hub_;
    fc::ipc::PipeServer         ipc_server_;
};

} // namespace fc
