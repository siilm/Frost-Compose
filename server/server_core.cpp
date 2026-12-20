#include "server_core.hpp"

#include "core/json_mini.hpp"
#include "core/install_root.hpp"

#include <windows.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <sstream>

namespace fc::server {

namespace fs = std::filesystem;

namespace {

std::string trim_ascii(std::string_view s) {
    size_t b = 0;
    while (b < s.size() && std::isspace(static_cast<unsigned char>(s[b]))) ++b;
    size_t e = s.size();
    while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1]))) --e;
    return std::string(s.substr(b, e - b));
}

std::string to_lower_ascii(std::string_view s) {
    std::string out(s);
    for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

std::wstring utf8_to_wide(std::string_view s) {
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring out(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), n);
    return out;
}

std::string wide_to_utf8(const std::wstring& ws) {
    if (ws.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, ws.data(), static_cast<int>(ws.size()),
                                      nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string out(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, ws.data(), static_cast<int>(ws.size()), out.data(), n, nullptr, nullptr);
    return out;
}

bool is_valid_instance_token(std::string_view s) {
    if (s.empty() || s.size() > 48 || s.front() == '.' || s.find("..") != std::string_view::npos) {
        return false;
    }
    for (unsigned char c : s) {
        const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                        (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.';
        if (!ok) return false;
    }
    return true;
}

bool extract_u64(std::string_view json, std::string_view key, uint64_t& out) {
    std::string raw;
    if (!fc::json::extract_raw_param(json, key, raw)) return false;
    raw = trim_ascii(raw);
    if (raw.empty() || raw[0] == '-') return false;
    for (char c : raw) {
        if (!std::isdigit(static_cast<unsigned char>(c))) return false;
    }
    char* end = nullptr;
    const unsigned long long v = std::strtoull(raw.c_str(), &end, 10);
    if (!end || *end != '\0') return false;
    out = static_cast<uint64_t>(v);
    return true;
}

std::string resolve_path_u8(const fs::path& base_dir, const std::string& p) {
    const std::string t = trim_ascii(p);
    if (t.empty()) return {};
    fs::path fp(utf8_to_wide(t));
    if (fp.is_relative() && !base_dir.empty()) {
        fp = base_dir / fp;
    }
    std::error_code ec;
    const fs::path norm = fs::weakly_canonical(fp, ec);
    return wide_to_utf8((ec ? fp.lexically_normal() : norm).wstring());
}

bool parse_ipc_hook_array(std::string_view raw_arr, std::vector<IpcHookCommand>& out, std::string& out_error) {
    out.clear();
    size_t i = 0;
    fc::json::detail::skip_ws(raw_arr, i);
    if (i >= raw_arr.size() || raw_arr[i++] != '[') {
        out_error = "IPC hook list must be a JSON array";
        return false;
    }
    fc::json::detail::skip_ws(raw_arr, i);
    while (i < raw_arr.size() && raw_arr[i] != ']') {
        std::string elem_raw;
        if (!fc::json::detail::skip_value(raw_arr, i, elem_raw) || elem_raw.empty() || elem_raw[0] != '{') {
            out_error = "IPC hook entry must be a JSON object";
            return false;
        }
        IpcHookCommand cmd{};
        if (!fc::json::extract_string_param(elem_raw, "method", cmd.method) || trim_ascii(cmd.method).empty()) {
            out_error = "IPC hook entry requires non-empty string field 'method'";
            return false;
        }
        cmd.method = trim_ascii(cmd.method);
        std::string params_raw;
        if (fc::json::extract_raw_param(elem_raw, "params", params_raw)) {
            params_raw = trim_ascii(params_raw);
            if (params_raw.empty() || params_raw[0] != '{') {
                out_error = "IPC hook 'params' must be a JSON object";
                return false;
            }
            cmd.params_json = params_raw;
        }
        uint64_t delay = 0;
        if (extract_u64(elem_raw, "delay_ms", delay)) {
            if (delay > 300000ull) {
                out_error = "IPC hook 'delay_ms' exceeds maximum 300000 ms";
                return false;
            }
            cmd.delay_ms = static_cast<uint32_t>(delay);
        }
        bool opt = false;
        if (fc::json::extract_bool_param(elem_raw, "optional", opt)) {
            cmd.optional = opt;
        }
        out.push_back(std::move(cmd));

        fc::json::detail::skip_ws(raw_arr, i);
        if (i < raw_arr.size() && raw_arr[i] == ',') {
            ++i;
            fc::json::detail::skip_ws(raw_arr, i);
        } else {
            break;
        }
    }
    if (i >= raw_arr.size() || raw_arr[i++] != ']') {
        out_error = "Unterminated IPC hook array";
        return false;
    }
    fc::json::detail::skip_ws(raw_arr, i);
    if (i != raw_arr.size()) {
        out_error = "Trailing tokens after IPC hook array";
        return false;
    }
    return true;
}

std::string utc_timestamp_iso8601() {
    SYSTEMTIME st{};
    GetSystemTime(&st);
    char buf[64]{};
    std::snprintf(buf, sizeof(buf), "%04u-%02u-%02uT%02u:%02u:%02u.%03uZ",
                  st.wYear, st.wMonth, st.wDay,
                  st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
    return buf;
}

} // namespace

bool rpc_succeeded(std::string_view response, uint32_t id, std::string& result) {
    std::string raw;
    if (!json::extract_string_param(response, "jsonrpc", raw) || raw != "2.0" ||
        !json::extract_raw_param(response, "id", raw) || raw != std::to_string(id) ||
        json::extract_raw_param(response, "error", raw) ||
        !json::extract_raw_param(response, "result", result)) return false;
    return !json::extract_raw_param(result, "ok", raw) || raw == "true";
}

Readiness check_status(std::string_view response, std::string_view instance, uint32_t pid) {
    std::string result, value, stage;
    bool dedicated = false;
    if (!rpc_succeeded(response, 1, result) ||
        !json::extract_string_param(result, "instance_id", value) || value != instance ||
        !json::extract_raw_param(result, "pid", value) || value != std::to_string(pid) ||
        !json::extract_string_param(result, "runtime_profile", value) || value != "server" ||
        !json::extract_string_param(result, "stage", stage) || stage == "activation_failed")
        return Readiness::Failed;
    if (stage != "mods_ready") return Readiness::Waiting;
    return json::extract_bool_param(result, "dedicated_mode", dedicated) && dedicated
        ? Readiness::Ready : Readiness::Failed;
}

bool is_loopback_bind(std::string_view bind_addr) {
    const std::string s = to_lower_ascii(trim_ascii(bind_addr));
    return s == "127.0.0.1" || s == "::1" || s == "[::1]" || s == "localhost";
}

bool constant_time_equals(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) return false;
    unsigned char diff = 0;
    for (size_t i = 0; i < a.size(); ++i) {
        diff |= static_cast<unsigned char>(a[i] ^ b[i]);
    }
    return diff == 0;
}

bool is_path_same_or_inside(const fs::path& root, const fs::path& candidate) {
    if (root.empty() || candidate.empty()) return false;
    std::error_code ec1, ec2;
    fs::path nr = fs::weakly_canonical(root, ec1);
    fs::path nc = fs::weakly_canonical(candidate, ec2);
    if (ec1) nr = root.lexically_normal();
    if (ec2) nc = candidate.lexically_normal();

    std::string sr = to_lower_ascii(wide_to_utf8(nr.generic_wstring()));
    std::string sc = to_lower_ascii(wide_to_utf8(nc.generic_wstring()));
    while (sr.size() > 1 && sr.back() == '/') sr.pop_back();
    while (sc.size() > 1 && sc.back() == '/') sc.pop_back();
    if (sr == sc) return true;
    return sc.size() > sr.size() && sc.starts_with(sr) && sc[sr.size()] == '/';
}

bool parse_server_config_json(std::string_view json_text,
                              const fs::path&  base_dir,
                              ServerConfig&    out_cfg,
                              std::string&     out_error,
                              const fs::path&  default_install_root) {
    out_cfg = ServerConfig{};
    out_error.clear();

    if (json_text.starts_with("\xef\xbb\xbf")) {
        json_text.remove_prefix(3);
    }

    size_t pos = 0;
    fc::json::detail::skip_ws(json_text, pos);
    if (pos >= json_text.size() || json_text[pos] != '{') {
        out_error = "Server config must be a JSON object";
        return false;
    }

    uint64_t schema = 0;
    if (!extract_u64(json_text, "schema_version", schema) || schema != kServerConfigSchemaVersion) {
        out_error = "Unsupported or missing schema_version (expected 1)";
        return false;
    }
    out_cfg.schema_version = static_cast<uint32_t>(schema);

    std::string s;
    if (fc::json::extract_string_param(json_text, "instance_id", s)) {
        out_cfg.instance_id = trim_ascii(s);
    }
    if (!is_valid_instance_token(out_cfg.instance_id)) {
        out_error = "Invalid instance_id (must be a safe token up to 48 chars)";
        return false;
    }

    if (!fc::json::extract_string_param(json_text, "datapack_dir", s) || trim_ascii(s).empty()) {
        out_error = "Missing required string field: datapack_dir";
        return false;
    }
    out_cfg.datapack_dir = resolve_path_u8(base_dir, s);

    if (!fc::json::extract_string_param(json_text, "game_assets_dir", s) || trim_ascii(s).empty()) {
        out_error = "Missing required string field: game_assets_dir";
        return false;
    }
    out_cfg.game_assets_dir = resolve_path_u8(base_dir, s);

    if (fc::json::extract_string_param(json_text, "launcher_exe", s) && !trim_ascii(s).empty()) {
        out_cfg.launcher_exe = resolve_path_u8(base_dir, s);
    }
    const auto root = out_cfg.launcher_exe.empty()
        ? (default_install_root.empty() ? base_dir : default_install_root)
        : fc::install_root(fs::path(utf8_to_wide(out_cfg.launcher_exe)).parent_path());
    if (fc::json::extract_string_param(json_text, "mods_dir", s) && !trim_ascii(s).empty()) {
        out_cfg.mods_dir = resolve_path_u8(base_dir, s);
    } else {
        out_cfg.mods_dir = resolve_path_u8(root, "mods");
    }

    if (fc::json::extract_string_param(json_text, "shared_assets_dir", s) && !trim_ascii(s).empty()) {
        out_cfg.shared_assets_dir = resolve_path_u8(base_dir, s);
    }
    if (fc::json::extract_string_param(json_text, "runtime_dll", s) && !trim_ascii(s).empty()) {
        out_cfg.runtime_dll = resolve_path_u8(base_dir, s);
    }
    if (fc::json::extract_string_param(json_text, "extra_args", s)) {
        out_cfg.extra_args = trim_ascii(s);
    }
    if (fc::json::extract_string_param(json_text, "player_name", s) && !trim_ascii(s).empty()) {
        out_cfg.player_name = trim_ascii(s);
    }
    if (fc::json::extract_string_param(json_text, "language", s) && !trim_ascii(s).empty()) {
        out_cfg.language = trim_ascii(s);
    }

    bool b = false;
    if (fc::json::extract_bool_param(json_text, "dev_mode", b)) out_cfg.dev_mode = b;
    if (fc::json::extract_bool_param(json_text, "force_launch", b)) out_cfg.force_launch = b;

    uint64_t u = 0;
    if (extract_u64(json_text, "stage0_timeout_ms", u)) {
        if (u < 5000 || u > 120000) {
            out_error = "stage0_timeout_ms must be between 5000 and 120000";
            return false;
        }
        out_cfg.stage0_timeout_ms = static_cast<uint32_t>(u);
    }
    if (extract_u64(json_text, "health_interval_ms", u)) {
        if (u < 1000 || u > 60000) {
            out_error = "health_interval_ms must be between 1000 and 60000";
            return false;
        }
        out_cfg.health_interval_ms = static_cast<uint32_t>(u);
    }

    // restart object
    std::string sub;
    if (fc::json::extract_raw_param(json_text, "restart", sub)) {
        if (fc::json::extract_bool_param(sub, "enabled", b)) out_cfg.restart.enabled = b;
        if (extract_u64(sub, "max_restarts", u)) {
            if (u > 100) { out_error = "restart.max_restarts exceeds 100"; return false; }
            out_cfg.restart.max_restarts = static_cast<uint32_t>(u);
        }
        if (extract_u64(sub, "window_seconds", u)) {
            if (u < 10 || u > 86400) { out_error = "restart.window_seconds must be 10..86400"; return false; }
            out_cfg.restart.window_seconds = static_cast<uint32_t>(u);
        }
        if (extract_u64(sub, "initial_backoff_ms", u)) {
            if (u < 500 || u > 120000) { out_error = "restart.initial_backoff_ms must be 500..120000"; return false; }
            out_cfg.restart.initial_backoff_ms = static_cast<uint32_t>(u);
        }
        if (extract_u64(sub, "max_backoff_ms", u)) {
            if (u < 500 || u > 600000) { out_error = "restart.max_backoff_ms must be 500..600000"; return false; }
            out_cfg.restart.max_backoff_ms = static_cast<uint32_t>(u);
        }
        if (extract_u64(sub, "stable_reset_seconds", u)) {
            if (u < 10 || u > 86400) { out_error = "restart.stable_reset_seconds must be 10..86400"; return false; }
            out_cfg.restart.stable_reset_seconds = static_cast<uint32_t>(u);
        }
        if (out_cfg.restart.max_backoff_ms < out_cfg.restart.initial_backoff_ms) {
            out_cfg.restart.max_backoff_ms = out_cfg.restart.initial_backoff_ms;
        }
    }

    // log object
    if (fc::json::extract_raw_param(json_text, "log", sub)) {
        if (fc::json::extract_string_param(sub, "dir", s) && !trim_ascii(s).empty()) {
            out_cfg.log.dir = resolve_path_u8(base_dir, s);
        } else {
            out_cfg.log.dir = resolve_path_u8(base_dir, "logs");
        }
        if (fc::json::extract_string_param(sub, "file_name", s) && !trim_ascii(s).empty()) {
            const std::string fn = trim_ascii(s);
            if (fn.find('/') != std::string::npos || fn.find('\\') != std::string::npos || fn.find("..") != std::string::npos) {
                out_error = "log.file_name must be a plain filename without path separators";
                return false;
            }
            out_cfg.log.file_name = fn;
        }
        if (extract_u64(sub, "max_bytes", u)) {
            if (u < 4096 || u > 512ull * 1024ull * 1024ull) {
                out_error = "log.max_bytes must be between 4096 and 512 MiB";
                return false;
            }
            out_cfg.log.max_bytes = u;
        }
        if (extract_u64(sub, "max_files", u)) {
            if (u < 1 || u > 50) {
                out_error = "log.max_files must be between 1 and 50";
                return false;
            }
            out_cfg.log.max_files = static_cast<uint32_t>(u);
        }
    } else {
        out_cfg.log.dir = resolve_path_u8(base_dir, "logs");
    }

    // Storage boundary guard: logs must NEVER reside inside protected trees.
    const fs::path log_dir_p(utf8_to_wide(out_cfg.log.dir));
    const fs::path eff_shared_p = out_cfg.shared_assets_dir.empty()
        ? fs::path(utf8_to_wide(resolve_path_u8(root, "shared_assets")))
        : fs::path(utf8_to_wide(out_cfg.shared_assets_dir));
    if (is_path_same_or_inside(fs::path(utf8_to_wide(out_cfg.game_assets_dir)), log_dir_p) ||
        is_path_same_or_inside(fs::path(utf8_to_wide(out_cfg.datapack_dir)), log_dir_p) ||
        is_path_same_or_inside(fs::path(utf8_to_wide(out_cfg.mods_dir)), log_dir_p) ||
        is_path_same_or_inside(eff_shared_p, log_dir_p)) {
        out_error = "log.dir must not reside inside game_assets_dir, datapack_dir, mods_dir, or shared_assets_dir";
        return false;
    }

    // control_api object
    out_cfg.control_api.pipe_name = std::string(R"(\\.\pipe\FrostCompose_server_)") + out_cfg.instance_id;
    if (fc::json::extract_raw_param(json_text, "control_api", sub)) {
        if (fc::json::extract_string_param(sub, "pipe_name", s) && !trim_ascii(s).empty()) {
            const std::string p = trim_ascii(s);
            if (!p.starts_with(R"(\\.\pipe\)")) {
                out_error = "control_api.pipe_name must start with \\\\.\\pipe\\";
                return false;
            }
            out_cfg.control_api.pipe_name = p;
        }
        if (fc::json::extract_bool_param(sub, "tcp_enabled", b)) out_cfg.control_api.tcp_enabled = b;
        if (fc::json::extract_string_param(sub, "tcp_bind", s) && !trim_ascii(s).empty()) {
            out_cfg.control_api.tcp_bind = trim_ascii(s);
        }
        if (extract_u64(sub, "tcp_port", u)) {
            if (u < 1024 || u > 65535) {
                out_error = "control_api.tcp_port must be 1024..65535";
                return false;
            }
            out_cfg.control_api.tcp_port = static_cast<uint16_t>(u);
        }
        if (fc::json::extract_string_param(sub, "auth_token", s)) {
            out_cfg.control_api.auth_token = trim_ascii(s);
        }
    }

    if (out_cfg.control_api.tcp_enabled && !is_loopback_bind(out_cfg.control_api.tcp_bind) &&
        out_cfg.control_api.auth_token.size() < 16) {
        out_error = "control_api.auth_token (>=16 chars) is required when tcp_bind is non-loopback";
        return false;
    }

    // Generic mod-agnostic IPC lifecycle hooks
    if (fc::json::extract_raw_param(json_text, "on_ready_ipc", sub)) {
        if (!parse_ipc_hook_array(sub, out_cfg.on_ready_ipc, out_error)) {
            out_error = "on_ready_ipc: " + out_error;
            return false;
        }
    }
    if (fc::json::extract_raw_param(json_text, "on_stop_ipc", sub)) {
        if (!parse_ipc_hook_array(sub, out_cfg.on_stop_ipc, out_error)) {
            out_error = "on_stop_ipc: " + out_error;
            return false;
        }
    }

    return true;
}

std::string format_example_server_config_json(std::string_view instance_id,
                                              std::string_view datapack_dir,
                                              std::string_view game_assets_dir) {
    const std::string id = instance_id.empty() ? "server-01" : std::string(instance_id);
    const std::string dp = datapack_dir.empty() ? "datapacks-v3/<datapack-id>" : std::string(datapack_dir);
    const std::string ga = game_assets_dir.empty() ? "C:/Program Files (x86)/Steam/steamapps/common/Battlefield 1" : std::string(game_assets_dir);

    std::ostringstream oss;
    oss << "{\n"
        << "  \"schema_version\": 1,\n"
        << "  \"instance_id\": " << fc::json::quote(id) << ",\n"
        << "  \"datapack_dir\": " << fc::json::quote(dp) << ",\n"
        << "  \"game_assets_dir\": " << fc::json::quote(ga) << ",\n"
        << "  \"mods_dir\": \"mods\",\n"
        << "  \"shared_assets_dir\": \"\",\n"
        << "  \"extra_args\": \"\",\n"
        << "  \"player_name\": \"DedicatedServer\",\n"
        << "  \"language\": \"en_US\",\n"
        << "  \"dev_mode\": false,\n"
        << "  \"force_launch\": false,\n"
        << "  \"stage0_timeout_ms\": 45000,\n"
        << "  \"health_interval_ms\": 5000,\n"
        << "  \"restart\": {\n"
        << "    \"enabled\": true,\n"
        << "    \"max_restarts\": 5,\n"
        << "    \"window_seconds\": 300,\n"
        << "    \"initial_backoff_ms\": 3000,\n"
        << "    \"max_backoff_ms\": 30000,\n"
        << "    \"stable_reset_seconds\": 120\n"
        << "  },\n"
        << "  \"log\": {\n"
        << "    \"dir\": \"logs\",\n"
        << "    \"file_name\": \"fc_server.log\",\n"
        << "    \"max_bytes\": 10485760,\n"
        << "    \"max_files\": 5\n"
        << "  },\n"
        << "  \"control_api\": {\n"
        << "    \"pipe_name\": " << fc::json::quote(std::string(R"(\\.\pipe\FrostCompose_server_)") + id) << ",\n"
        << "    \"tcp_enabled\": false,\n"
        << "    \"tcp_bind\": \"127.0.0.1\",\n"
        << "    \"tcp_port\": 25300,\n"
        << "    \"auth_token\": \"\"\n"
        << "  },\n"
        << "  \"on_ready_ipc\": [],\n"
        << "  \"on_stop_ipc\": []\n"
        << "}\n";
    return oss.str();
}

RestartTracker::RestartTracker(const RestartPolicy& policy) : policy_(policy) {}

void RestartTracker::update_policy(const RestartPolicy& policy) {
    policy_ = policy;
}

void RestartTracker::reset() {
    exit_timestamps_ms_.clear();
    consecutive_failures_ = 0;
}

RestartDecision RestartTracker::record_unexpected_exit(uint64_t now_ms, uint64_t last_uptime_ms) {
    RestartDecision d{};
    if (!policy_.enabled) {
        d.should_restart = false;
        d.reason = "restart policy disabled";
        return d;
    }

    const uint64_t stable_ms = static_cast<uint64_t>(policy_.stable_reset_seconds) * 1000ull;
    if (last_uptime_ms >= stable_ms) {
        consecutive_failures_ = 0;
    }

    const uint64_t window_ms = static_cast<uint64_t>(policy_.window_seconds) * 1000ull;
    exit_timestamps_ms_.erase(
        std::remove_if(exit_timestamps_ms_.begin(), exit_timestamps_ms_.end(),
                       [&](uint64_t ts) { return now_ms >= ts && (now_ms - ts) > window_ms; }),
        exit_timestamps_ms_.end());

    exit_timestamps_ms_.push_back(now_ms);
    d.restarts_in_window = static_cast<uint32_t>(exit_timestamps_ms_.size());

    if (d.restarts_in_window > policy_.max_restarts) {
        d.should_restart = false;
        d.reason = "crash loop limit reached (" + std::to_string(d.restarts_in_window) +
                   " exits within " + std::to_string(policy_.window_seconds) + "s window)";
        return d;
    }

    uint64_t backoff = policy_.initial_backoff_ms;
    for (uint32_t i = 0; i < consecutive_failures_ && backoff < policy_.max_backoff_ms; ++i) {
        backoff = (std::min)(backoff * 2ull, static_cast<uint64_t>(policy_.max_backoff_ms));
    }
    ++consecutive_failures_;
    ++total_restarts_;

    d.should_restart = true;
    d.backoff_ms = static_cast<uint32_t>(backoff);
    d.reason = "scheduled restart #" + std::to_string(total_restarts_) +
               " after " + std::to_string(d.backoff_ms) + "ms backoff";
    return d;
}

bool RotatingFileLogger::configure(const fs::path&    log_dir,
                                   const std::string& file_name,
                                   uint64_t           max_bytes,
                                   uint32_t           max_files,
                                   std::string&       out_error) {
    std::lock_guard<std::mutex> lk(mu_);
    out_error.clear();
    std::error_code ec;
    fs::create_directories(log_dir, ec);
    if (ec) {
        out_error = "Cannot create log directory: " + ec.message();
        return false;
    }
    dir_ = log_dir;
    file_name_ = file_name.empty() ? "fc_server.log" : file_name;
    max_bytes_ = (std::max)(max_bytes, static_cast<uint64_t>(4096));
    max_files_ = (std::max)(max_files, 1u);
    configured_ = true;
    return true;
}

fs::path RotatingFileLogger::current_path() const {
    std::lock_guard<std::mutex> lk(mu_);
    return dir_ / utf8_to_wide(file_name_);
}

void RotatingFileLogger::rotate_locked() {
    const fs::path base = dir_ / utf8_to_wide(file_name_);
    std::error_code ec;
    if (!fs::exists(base, ec)) return;
    const uint64_t sz = static_cast<uint64_t>(fs::file_size(base, ec));
    if (ec || sz < max_bytes_) return;

    if (max_files_ == 1) {
        fs::remove(base, ec);
        return;
    }

    const fs::path oldest = dir_ / utf8_to_wide(file_name_ + "." + std::to_string(max_files_ - 1));
    fs::remove(oldest, ec);
    for (uint32_t idx = max_files_ - 1; idx > 1; --idx) {
        const fs::path src = dir_ / utf8_to_wide(file_name_ + "." + std::to_string(idx - 1));
        const fs::path dst = dir_ / utf8_to_wide(file_name_ + "." + std::to_string(idx));
        if (fs::exists(src, ec)) {
            MoveFileExW(src.c_str(), dst.c_str(), MOVEFILE_REPLACE_EXISTING);
        }
    }
    const fs::path first_backup = dir_ / utf8_to_wide(file_name_ + ".1");
    MoveFileExW(base.c_str(), first_backup.c_str(), MOVEFILE_REPLACE_EXISTING);
}

void RotatingFileLogger::log(std::string_view level, std::string_view message) {
    const std::string line = "[" + utc_timestamp_iso8601() + "] [" + std::string(level) + "] " +
                             std::string(message) + "\n";
    std::lock_guard<std::mutex> lk(mu_);
    std::fwrite(line.data(), 1, line.size(), stdout);
    std::fflush(stdout);
    if (!configured_) return;
    rotate_locked();
    const fs::path p = dir_ / utf8_to_wide(file_name_);
    std::ofstream ofs(p, std::ios::binary | std::ios::app);
    if (ofs.is_open()) {
        ofs.write(line.data(), static_cast<std::streamsize>(line.size()));
    }
}

bool extract_bearer_token(std::string_view auth_header, std::string& out_token) {
    out_token.clear();
    const std::string trimmed = trim_ascii(auth_header);
    if (trimmed.size() < 7) return false;
    if (to_lower_ascii(trimmed.substr(0, 7)) != "bearer ") return false;
    out_token = trim_ascii(std::string_view(trimmed).substr(7));
    return !out_token.empty();
}

} // namespace fc::server
