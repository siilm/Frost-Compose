#pragma once

#include <cstdint>
#include <filesystem>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace fc::server {

constexpr uint32_t kServerConfigSchemaVersion = 1;

struct IpcHookCommand {
    std::string method;
    std::string params_json = "{}";
    uint32_t    delay_ms = 0;
    bool        optional = false;
};

struct RestartPolicy {
    bool     enabled = true;
    uint32_t max_restarts = 5;
    uint32_t window_seconds = 300;
    uint32_t initial_backoff_ms = 3000;
    uint32_t max_backoff_ms = 30000;
    uint32_t stable_reset_seconds = 120;
};

struct LogConfig {
    std::string dir = "logs";
    std::string file_name = "fc_server.log";
    uint64_t    max_bytes = 10ull * 1024ull * 1024ull; // 10 MiB
    uint32_t    max_files = 5;
};

struct ControlApiConfig {
    std::string pipe_name; // Defaults to \\.\pipe\FrostCompose_server_<instance_id>
    bool        tcp_enabled = false;
    std::string tcp_bind = "127.0.0.1";
    uint16_t    tcp_port = 25300;
    std::string auth_token; // Required (>=16 chars) when tcp_enabled && !is_loopback_bind(tcp_bind)
};

struct ServerConfig {
    uint32_t    schema_version = kServerConfigSchemaVersion;
    std::string instance_id = "server-01";
    std::string datapack_dir;
    std::string game_assets_dir;
    std::string mods_dir = "mods";
    std::string shared_assets_dir;
    std::string runtime_dll;
    std::string launcher_exe;
    std::string extra_args;
    std::string player_name = "DedicatedServer";
    std::string language = "en_US";
    bool        dev_mode = false;
    bool        force_launch = false;
    uint32_t    stage0_timeout_ms = 45000;
    uint32_t    health_interval_ms = 5000;

    RestartPolicy              restart{};
    LogConfig                  log{};
    ControlApiConfig           control_api{};
    std::vector<IpcHookCommand> on_ready_ipc;
    std::vector<IpcHookCommand> on_stop_ipc;
};

enum class Readiness { Waiting, Ready, Failed };
bool rpc_succeeded(std::string_view response, uint32_t id, std::string& result);
Readiness check_status(std::string_view response, std::string_view instance, uint32_t pid);

// Returns true if bind address is a loopback literal ("127.0.0.1", "::1", "localhost").
bool is_loopback_bind(std::string_view bind_addr);

// Constant-time string comparison for bearer auth tokens.
bool constant_time_equals(std::string_view a, std::string_view b);

// Returns true if candidate is equal to or nested inside root (case-insensitive on Windows).
bool is_path_same_or_inside(const std::filesystem::path& root, const std::filesystem::path& candidate);

// Parses server.json into ServerConfig and resolves relative paths against base_dir.
// Validates schema_version, required fields, security constraints (auth_token on non-loopback TCP),
// and ensures log directory never resides inside game_assets_dir, datapack_dir, mods_dir or shared_assets_dir. Explicit paths remain relative to base_dir.
bool parse_server_config_json(std::string_view             json_text,
                              const std::filesystem::path& base_dir,
                              ServerConfig&                out_cfg,
                              std::string&                 out_error,
                              const std::filesystem::path& default_install_root = {});

// Generates a ready-to-edit mod-agnostic example server.json.
std::string format_example_server_config_json(std::string_view instance_id,
                                              std::string_view datapack_dir,
                                              std::string_view game_assets_dir);

struct RestartDecision {
    bool        should_restart = false;
    uint32_t    backoff_ms = 0;
    uint32_t    restarts_in_window = 0;
    std::string reason;
};

// Bounded sliding-window restart policy with exponential backoff and stability reset.
class RestartTracker {
public:
    explicit RestartTracker(const RestartPolicy& policy);

    void update_policy(const RestartPolicy& policy);
    void reset();
    RestartDecision record_unexpected_exit(uint64_t now_ms, uint64_t last_uptime_ms);
    uint32_t total_restarts() const noexcept { return total_restarts_; }

private:
    RestartPolicy         policy_{};
    std::vector<uint64_t> exit_timestamps_ms_;
    uint32_t              consecutive_failures_ = 0;
    uint32_t              total_restarts_ = 0;
};

// Thread-safe rotating UTF-8 log writer (never writes into protected game/datapack/mods trees).
class RotatingFileLogger {
public:
    RotatingFileLogger() = default;
    bool configure(const std::filesystem::path& log_dir,
                   const std::string&           file_name,
                   uint64_t                     max_bytes,
                   uint32_t                     max_files,
                   std::string&                 out_error);

    void log(std::string_view level, std::string_view message);
    std::filesystem::path current_path() const;

private:
    void rotate_locked();

    mutable std::mutex    mu_;
    std::filesystem::path dir_;
    std::string           file_name_ = "fc_server.log";
    uint64_t              max_bytes_ = 10ull * 1024ull * 1024ull;
    uint32_t              max_files_ = 5;
    bool                  configured_ = false;
};

// Extracts Bearer token from an HTTP Authorization header (case-insensitive scheme).
bool extract_bearer_token(std::string_view auth_header, std::string& out_token);

} // namespace fc::server
