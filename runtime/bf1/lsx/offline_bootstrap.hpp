#pragma once

#include "bf1/lsx/native_lsx_server.hpp"
#include "core/inline_hook.hpp"
#include "core/pe_info.hpp"

#include <atomic>
#include <cstdint>
#include <string>

namespace fc::bf1::lsx {

struct OfflineBootstrapTelemetry {
    bool     active                = false;
    uint16_t lsx_port              = 0;
    bool     ws2_hooked            = false;
    bool     reg_virtualizer_ready = false;
    bool     platform_check_hooked = false;
    int64_t  stage0_ready_qpc      = 0;
    int64_t  first_reg_query_qpc   = 0;
    int64_t  first_lsx_connect_qpc = 0;
    uint32_t lsx_connections       = 0;
    uint32_t lsx_requests          = 0;
    uint64_t persona_id            = 0;
    uint64_t user_id               = 0;
    std::string player_name;
    std::string instance_id;
};

/*
 * Stage 0 Offline Platform Bootstrap (runtime/bf1/lsx/).
 * - Starts white-box NativeLsxServer on 127.0.0.1:0 (exclusive per-instance port).
 * - Redirects loopback Origin LSX ports (3215 / 3216 / EALsxPort) to NativeLsxServer via InlineHookManager.
 * - Virtualizes HKLM\SOFTWARE\Wow6432Node\Origin\ClientPath in-process (zero HKLM writes).
 * - Satisfies BF1 5161504 parent-process distribution-platform check via reversible unique-AOB hook.
 */
class OfflineBootstrap {
public:
    OfflineBootstrap() = default;
    ~OfflineBootstrap();

    OfflineBootstrap(const OfflineBootstrap&) = delete;
    OfflineBootstrap& operator=(const OfflineBootstrap&) = delete;

    // Seed standard Origin launch environment variables (only sets missing keys).
    static void seed_origin_env_defaults();

    // Parse NativeLsxConfig + instance_id from FC_* environment variables.
    static NativeLsxConfig load_config_from_env(std::string& out_instance_id);

    // Execute Stage 0 initialization synchronously before host ResumeThread.
    bool start_stage0(fc::core::InlineHookManager& hook_mgr,
                      const NativeLsxConfig& cfg,
                      const std::string& instance_id,
                      std::string& out_error,
                      const fc::pe::ModuleFingerprint* host_fp = nullptr);

    void shutdown(fc::core::InlineHookManager& hook_mgr);

    OfflineBootstrapTelemetry telemetry() const;
    bool is_active() const { return active_.load(std::memory_order_acquire); }
    uint16_t lsx_port() const { return lsx_server_.port(); }

private:
    NativeLsxServer   lsx_server_;
    std::atomic<bool> active_{false};
    std::string       instance_id_;
    uint64_t          hook_connect_   = 0;
    uint64_t          hook_local_tcp_ = 0;
    uint64_t          hook_reg_open_  = 0;
    uint64_t          hook_reg_query_ = 0;
    uint64_t          hook_reg_close_      = 0;
    uint64_t          hook_mutex_ex_       = 0;
    uint64_t          hook_platform_check_ = 0;
    int64_t           stage0_ready_qpc_ = 0;
};

} // namespace fc::bf1::lsx
