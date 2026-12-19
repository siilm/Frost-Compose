#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <shellapi.h>

#include "server_core.hpp"
#include "core/exit_intent.hpp"
#include "core/json_mini.hpp"
#include "core/install_root.hpp"
#include "core/pipe_rpc.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace {

namespace fs = std::filesystem;

constexpr size_t   kMaxHttpBodyBytes = 1024u * 1024u;
constexpr const wchar_t* kDefaultDaemonPipe = LR"(\\.\pipe\FrostCompose_server_server-01)";

std::atomic<bool> g_stop_signal{false};

BOOL WINAPI console_ctrl_handler(DWORD ctrl_type) {
    switch (ctrl_type) {
        case CTRL_C_EVENT:
        case CTRL_BREAK_EVENT:
        case CTRL_CLOSE_EVENT:
        case CTRL_SHUTDOWN_EVENT:
            g_stop_signal.store(true, std::memory_order_release);
            return TRUE;
        default:
            return FALSE;
    }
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

std::wstring utf8_to_wide(std::string_view s) {
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring out(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), n);
    return out;
}

fs::path current_exe_dir() {
    wchar_t buf[MAX_PATH * 4]{};
    const DWORD len = GetModuleFileNameW(nullptr, buf, static_cast<DWORD>(std::size(buf)));
    if (len == 0 || len >= std::size(buf)) return fs::current_path();
    return fs::path(std::wstring(buf, len)).parent_path();
}

bool read_file_text(const fs::path& p, std::string& out) {
    std::ifstream ifs(p, std::ios::binary);
    if (!ifs.is_open()) return false;
    out.assign(std::istreambuf_iterator<char>(ifs), {});
    return !ifs.bad();
}

std::wstring quote_arg(const std::wstring& arg) {
    if (arg.empty()) return L"\"\"";
    if (arg.find_first_of(L" \t\"") == std::wstring::npos) return arg;
    std::wstring out = L"\"";
    size_t bs = 0;
    for (wchar_t c : arg) {
        if (c == L'\\') {
            ++bs;
        } else if (c == L'"') {
            out.append(bs * 2 + 1, L'\\');
            out.push_back(L'"');
            bs = 0;
        } else {
            out.append(bs, L'\\');
            bs = 0;
            out.push_back(c);
        }
    }
    out.append(bs * 2, L'\\');
    out.push_back(L'"');
    return out;
}

struct ChildOutput {
    bool        launched = false;
    DWORD       exit_code = 1;
    std::string stdout_text;
    std::string error;
};

ChildOutput run_process_capture(const fs::path&                 exe_path,
                                const std::vector<std::wstring>& args,
                                uint32_t                        timeout_ms) {
    ChildOutput out{};
    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;

    HANDLE hRead = nullptr, hWrite = nullptr;
    if (!CreatePipe(&hRead, &hWrite, &sa, 0)) {
        out.error = "CreatePipe failed";
        return out;
    }
    SetHandleInformation(hRead, HANDLE_FLAG_INHERIT, 0);

    std::wstring cmd = quote_arg(exe_path.wstring());
    for (const auto& a : args) {
        cmd += L" ";
        cmd += quote_arg(a);
    }

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = hWrite;
    si.hStdError = hWrite;
    si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);

    PROCESS_INFORMATION pi{};
    std::vector<wchar_t> mutable_cmd(cmd.begin(), cmd.end());
    mutable_cmd.push_back(L'\0');

    const BOOL ok = CreateProcessW(exe_path.c_str(), mutable_cmd.data(), nullptr, nullptr, TRUE,
                                   CREATE_NO_WINDOW, nullptr, exe_path.parent_path().c_str(), &si, &pi);
    CloseHandle(hWrite);
    if (!ok) {
        CloseHandle(hRead);
        out.error = "CreateProcessW failed for " + wide_to_utf8(exe_path.wstring()) +
                    " (GetLastError=" + std::to_string(GetLastError()) + ")";
        return out;
    }
    out.launched = true;

    std::string captured;
    std::thread reader([&]() {
        char buf[4096];
        DWORD got = 0;
        while (ReadFile(hRead, buf, sizeof(buf), &got, nullptr) && got > 0) {
            if (captured.size() < 256u * 1024u) {
                captured.append(buf, got);
            }
        }
    });

    const DWORD wait_rc = WaitForSingleObject(pi.hProcess, timeout_ms);
    if (wait_rc == WAIT_TIMEOUT) {
        TerminateProcess(pi.hProcess, 124);
        WaitForSingleObject(pi.hProcess, 3000);
        out.error = "Process timed out after " + std::to_string(timeout_ms) + " ms";
    }
    GetExitCodeProcess(pi.hProcess, &out.exit_code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    if (reader.joinable()) reader.join();
    CloseHandle(hRead);
    out.stdout_text = std::move(captured);
    return out;
}

std::string rpc_ok(std::string_view id_raw, std::string_view result_json) {
    return "{\"jsonrpc\":\"2.0\",\"id\":" + std::string(id_raw) +
           ",\"result\":" + std::string(result_json) + "}";
}

std::string rpc_err(std::string_view id_raw, int code, std::string_view message) {
    return "{\"jsonrpc\":\"2.0\",\"id\":" + std::string(id_raw) +
           ",\"error\":{\"code\":" + std::to_string(code) +
           ",\"message\":" + fc::json::quote(message) + "}}";
}

class ServerSupervisor {
public:
    ServerSupervisor(fs::path config_path, fc::server::ServerConfig cfg)
        : config_path_(std::move(config_path)),
          cfg_(std::move(cfg)),
          restart_tracker_(cfg_.restart),
          started_tick_ms_(GetTickCount64()) {}

    int run() {
        std::string err;
        if (!logger_.configure(utf8_to_wide(cfg_.log.dir), cfg_.log.file_name,
                               cfg_.log.max_bytes, cfg_.log.max_files, err)) {
            std::cerr << "[ERROR] Logger setup failed: " << err << "\n";
            return 1;
        }

        resolve_binaries();
        logger_.log("INFO", "fc_server starting | instance_id=" + cfg_.instance_id +
                            " control_pipe=" + cfg_.control_api.pipe_name +
                            " tcp_enabled=" + (cfg_.control_api.tcp_enabled ? "true" : "false") +
                            (cfg_.control_api.tcp_enabled
                                 ? (" tcp=" + cfg_.control_api.tcp_bind + ":" + std::to_string(cfg_.control_api.tcp_port))
                                 : ""));

        std::thread pipe_thread(&ServerSupervisor::pipe_control_loop, this);
        std::thread tcp_thread;
        if (cfg_.control_api.tcp_enabled) {
            tcp_thread = std::thread(&ServerSupervisor::tcp_control_loop, this);
        }

        supervisor_loop();

        shutdown_requested_.store(true, std::memory_order_release);
        wake_control_servers();
        if (pipe_thread.joinable()) pipe_thread.join();
        if (tcp_thread.joinable()) tcp_thread.join();
        logger_.log("INFO", "fc_server stopped cleanly");
        return 0;
    }

private:
    void resolve_binaries() {
        const fs::path exe_dir = current_exe_dir();
        if (cfg_.launcher_exe.empty()) {
            launcher_exe_ = exe_dir / L"fc_launcher.exe";
        } else {
            launcher_exe_ = fs::path(utf8_to_wide(cfg_.launcher_exe));
        }
        if (cfg_.runtime_dll.empty()) {
            runtime_dll_ = exe_dir / L"fc_runtime.dll";
        } else {
            runtime_dll_ = fs::path(utf8_to_wide(cfg_.runtime_dll));
        }
    }

    bool should_stop() const noexcept {
        return shutdown_requested_.load(std::memory_order_acquire) ||
               g_stop_signal.load(std::memory_order_acquire);
    }

    void sleep_interruptible_ms(uint32_t ms) {
        const ULONGLONG end = GetTickCount64() + ms;
        while (!should_stop() && !restart_requested_.load(std::memory_order_acquire)) {
            const ULONGLONG now = GetTickCount64();
            if (now >= end) break;
            const DWORD step = static_cast<DWORD>((std::min)(static_cast<ULONGLONG>(200), end - now));
            Sleep(step);
        }
    }

    void set_state(const std::string& st, const std::string& err_msg = {}) {
        std::lock_guard<std::mutex> lk(mu_);
        state_ = st;
        if (!err_msg.empty()) last_error_ = err_msg;
    }

    bool launch_managed_instance(const fc::server::ServerConfig& config, DWORD& out_pid, HANDLE& out_proc, std::string& out_pipe, std::string& out_err) {
        out_pid = 0;
        out_proc = nullptr;
        out_pipe.clear();
        out_err.clear();

        if (!fs::is_regular_file(launcher_exe_)) {
            out_err = "fc_launcher.exe not found: " + wide_to_utf8(launcher_exe_.wstring());
            return false;
        }

        const uint64_t stamp = GetTickCount64();
        const std::string inst_id = config.instance_id;
        const std::string pipe_u8 = std::string(R"(\\.\pipe\FrostCompose_dedicated_)") +
                                    inst_id + "_" + std::to_string(stamp);

        std::vector<std::wstring> args;
        args.push_back(L"launch");
        args.push_back(L"--datapack-dir");
        args.push_back(utf8_to_wide(config.datapack_dir));
        args.push_back(L"--game-assets-dir");
        args.push_back(utf8_to_wide(config.game_assets_dir));
        args.push_back(L"--profile");
        args.push_back(L"server");
        args.push_back(L"--instance-id");
        args.push_back(utf8_to_wide(inst_id));
        args.push_back(L"--pipe");
        args.push_back(utf8_to_wide(pipe_u8));
        args.push_back(L"--stage0-timeout-ms");
        args.push_back(std::to_wstring(config.stage0_timeout_ms));
        args.push_back(L"--json");
        if (!config.mods_dir.empty()) {
            args.push_back(L"--mods-dir");
            args.push_back(utf8_to_wide(config.mods_dir));
        }
        if (!config.shared_assets_dir.empty()) {
            args.push_back(L"--shared-assets-dir");
            args.push_back(utf8_to_wide(config.shared_assets_dir));
        }
        if (fs::is_regular_file(runtime_dll_)) {
            args.push_back(L"--dll");
            args.push_back(runtime_dll_.wstring());
        }
        if (!config.player_name.empty()) {
            args.push_back(L"--player-name");
            args.push_back(utf8_to_wide(config.player_name));
        }
        if (!config.language.empty()) {
            args.push_back(L"--language");
            args.push_back(utf8_to_wide(config.language));
        }
        if (!config.extra_args.empty()) {
            args.push_back(L"--args");
            args.push_back(utf8_to_wide(config.extra_args));
        }
        if (config.force_launch) args.push_back(L"--force-launch");
        if (config.dev_mode) args.push_back(L"--dev-mode");

        logger_.log("INFO", "Launching Dedicated Server via fc_launcher (pipe=" + pipe_u8 + ")");
        const auto res = run_process_capture(launcher_exe_, args, config.stage0_timeout_ms + 30000u);
        if (!res.launched) {
            out_err = res.error;
            return false;
        }
        if (res.exit_code != 0) {
            std::string json_err;
            fc::json::extract_string_param(res.stdout_text, "error", json_err);
            out_err = "fc_launcher launch failed (exit=" + std::to_string(res.exit_code) +
                      (json_err.empty() ? ("): " + res.stdout_text) : ("): " + json_err));
            return false;
        }

        double pid_d = 0.0;
        if (!fc::json::extract_double_param(res.stdout_text, "pid", pid_d) || pid_d <= 0.0) {
            out_err = "fc_launcher returned ok=true without valid pid: " + res.stdout_text;
            return false;
        }
        out_pid = static_cast<DWORD>(pid_d);
        std::string returned_pipe;
        if (fc::json::extract_string_param(res.stdout_text, "pipe", returned_pipe) && !returned_pipe.empty()) {
            out_pipe = returned_pipe;
        } else {
            out_pipe = pipe_u8;
        }

        out_proc = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_TERMINATE, FALSE, out_pid);
        if (!out_proc) {
            out_err = "Launched PID " + std::to_string(out_pid) + " but OpenProcess failed (err=" +
                      std::to_string(GetLastError()) + ")";
            return false;
        }
        return true;
    }

    bool run_ipc_hooks(DWORD pid, const std::string& runtime_pipe,
                       const std::vector<fc::server::IpcHookCommand>& hooks,
                       const char*                              phase_name) {
        const bool starting = std::string_view(phase_name) == "on_ready_ipc";
        const auto deadline = GetTickCount64() + (starting ? 300000ULL : 20000ULL);
        const std::wstring wpipe = utf8_to_wide(runtime_pipe);
        for (size_t idx = 0; idx < hooks.size(); ++idx) {
            const auto& h = hooks[idx];
            if (h.delay_ms > 0) {
                const ULONGLONG end = GetTickCount64() + h.delay_ms;
                while (GetTickCount64() < end) {
                    if (GetTickCount64() >= deadline || (starting && should_stop())) return false;
                    Sleep(100);
                }
            }
            const std::string req = "{\"jsonrpc\":\"2.0\",\"id\":" + std::to_string(idx + 1) +
                                    ",\"method\":" + fc::json::quote(h.method) +
                                    ",\"params\":" + h.params_json + "}";
            std::string resp;
            const auto now = GetTickCount64();
            if (now >= deadline || (starting && should_stop())) return false;
            const auto timeout = static_cast<uint32_t>((std::min)(deadline - now, 15000ULL));
            std::string result;
            const bool ok = fc::pipe::call(wpipe, req, resp, timeout, nullptr, pid) &&
                            fc::server::rpc_succeeded(resp, static_cast<uint32_t>(idx + 1), result);
            logger_.log(ok ? "INFO" : (h.optional ? "WARN" : "ERROR"),
                        std::string(phase_name) + "[" + std::to_string(idx) + "] method=" + h.method +
                        (ok ? " ok" : " failed"));
            if (!ok && !h.optional) return false;
        }
        return true;
    }

    bool wait_for_mods(HANDLE process, DWORD pid, const std::wstring& pipe, const std::string& id) {
        const auto deadline = GetTickCount64() + 60000;
        while (!should_stop() && GetTickCount64() < deadline && WaitForSingleObject(process, 0) == WAIT_TIMEOUT) {
            std::string response;
            if (fc::pipe::call(pipe, R"({"jsonrpc":"2.0","id":1,"method":"status","params":{}})",
                               response, 2000, nullptr, pid)) {
                const auto state = fc::server::check_status(response, id, pid);
                if (state == fc::server::Readiness::Failed) return false;
                if (state == fc::server::Readiness::Ready) {
                    std::lock_guard lock(mu_);
                    last_runtime_status_json_ = std::move(response);
                    return true;
                }
            }
            if (WaitForSingleObject(process, 200) != WAIT_TIMEOUT) break;
        }
        return false;
    }

    void stop_managed_instance(HANDLE& hProc, DWORD& pid, std::string& runtime_pipe, bool run_hooks = true) {
        if (!hProc) return;
        set_state("stopping");
        // Keep the signal alive across stop hooks even when the supervisor loop has already ended.
        const fc::core::ExitIntent exit_intent(hProc);
        if (run_hooks && !exit_intent.requested() && !runtime_pipe.empty() && !stop_hooks_.empty() &&
            !run_ipc_hooks(pid, runtime_pipe, stop_hooks_, "on_stop_ipc")) {
            logger_.log("ERROR", "Stop hooks incomplete; proceeding with host shutdown");
        }
        if (!exit_intent.requested() && !runtime_pipe.empty() && WaitForSingleObject(hProc, 0) == WAIT_TIMEOUT &&
            fs::is_regular_file(launcher_exe_)) {
            logger_.log("INFO", "Requesting graceful stop via fc_launcher stop (pid=" + std::to_string(pid) + ")");
            const auto stop_res = run_process_capture(
                launcher_exe_, {L"stop", L"--pipe", utf8_to_wide(runtime_pipe)}, 15000);
            if (!stop_res.launched || stop_res.exit_code != 0) {
                logger_.log("WARN", "fc_launcher stop returned exit=" + std::to_string(stop_res.exit_code) +
                                    " output=" + stop_res.stdout_text);
            }
        }
        if (WaitForSingleObject(hProc, 10000) != WAIT_OBJECT_0) {
            logger_.log("WARN", "Managed process PID " + std::to_string(pid) + " did not exit in time; terminating");
            TerminateProcess(hProc, 1);
            WaitForSingleObject(hProc, 5000);
        }
        CloseHandle(hProc);
        hProc = nullptr;
        pid = 0;
        runtime_pipe.clear();
        {
            std::lock_guard<std::mutex> lk(mu_);
            child_pid_ = 0;
            runtime_pipe_.clear();
            last_runtime_status_json_.clear();
        }
    }

    void supervisor_loop() {
        HANDLE hProc = nullptr;
        DWORD pid = 0;
        std::string runtime_pipe;
        ULONGLONG instance_start_ms = 0;

        while (!should_stop()) {
            // If crash-loop stopped, idle until manual restart or stop signal.
            if (crash_loop_stopped_.load(std::memory_order_acquire)) {
                if (restart_requested_.exchange(false, std::memory_order_acq_rel)) {
                    logger_.log("INFO", "Manual restart requested; clearing crash-loop lockout");
                    crash_loop_stopped_.store(false, std::memory_order_release);
                    {
                        std::lock_guard<std::mutex> lk(mu_);
                        restart_tracker_.reset();
                        last_error_.clear();
                    }
                } else {
                    Sleep(200);
                    continue;
                }
            }

            set_state("launching");
            std::string launch_err;
            const auto config = [this] { std::lock_guard lock(mu_); return cfg_; }();
            stop_hooks_ = config.on_stop_ipc;
            if (!launch_managed_instance(config, pid, hProc, runtime_pipe, launch_err)) {
                logger_.log("ERROR", "Launch failed: " + launch_err);
                set_state("launch_failed", launch_err);
                fc::server::RestartDecision dec{};
                {
                    std::lock_guard<std::mutex> lk(mu_);
                    dec = restart_tracker_.record_unexpected_exit(GetTickCount64(), 0);
                }
                if (!dec.should_restart) {
                    logger_.log("ERROR", "Entering crash_loop_stopped: " + dec.reason);
                    set_state("crash_loop_stopped", dec.reason);
                    crash_loop_stopped_.store(true, std::memory_order_release);
                    continue;
                }
                logger_.log("WARN", "Will retry launch: " + dec.reason);
                set_state("backoff");
                sleep_interruptible_ms(dec.backoff_ms);
                continue;
            }

            fc::core::ExitIntent exit_intent(hProc);
            if (!exit_intent.valid()) {
                stop_managed_instance(hProc, pid, runtime_pipe, false);
                set_state("initialization_failed", "Cannot track child exit intent");
                crash_loop_stopped_ = true;
                continue;
            }
            instance_start_ms = GetTickCount64();
            {
                std::lock_guard<std::mutex> lk(mu_);
                child_pid_ = pid;
                runtime_pipe_ = runtime_pipe;
                last_error_.clear();
                consecutive_ipc_misses_ = 0;
                ++launch_count_;
            }
            set_state("initializing");
            const std::wstring wpipe = utf8_to_wide(runtime_pipe);
            const bool ready = wait_for_mods(hProc, pid, wpipe, config.instance_id);
            if (!ready || !run_ipc_hooks(pid, runtime_pipe, config.on_ready_ipc, "on_ready_ipc")) {
                stop_managed_instance(hProc, pid, runtime_pipe, ready);
                if (should_stop()) break;
                const std::string reason = ready ? "Required startup IPC failed" : "Dedicated ModsReady failed or timed out";
                logger_.log("ERROR", reason);
                set_state("initialization_failed", reason);
                crash_loop_stopped_.store(true, std::memory_order_release);
                continue;
            }
            set_state("running");
            logger_.log("INFO", "Dedicated Server ready | pid=" + std::to_string(pid) + " pipe=" + runtime_pipe);
            ULONGLONG next_health_ms = GetTickCount64() + config.health_interval_ms;
            while (!should_stop()) {
                if (restart_requested_.exchange(false, std::memory_order_acq_rel)) {
                    logger_.log("INFO", "Graceful restart requested via control API");
                    stop_managed_instance(hProc, pid, runtime_pipe);
                    {
                        std::lock_guard<std::mutex> lk(mu_);
                        restart_tracker_.reset();
                    }
                    break;
                }

                const DWORD wait_rc = WaitForSingleObject(hProc, 250);
                if (wait_rc == WAIT_OBJECT_0) {
                    DWORD exit_code = 0;
                    GetExitCodeProcess(hProc, &exit_code);
                    const ULONGLONG uptime = GetTickCount64() - instance_start_ms;
                    CloseHandle(hProc);
                    hProc = nullptr;
                    pid = 0;
                    runtime_pipe.clear();
                    {
                        std::lock_guard<std::mutex> lk(mu_);
                        child_pid_ = 0;
                        runtime_pipe_.clear();
                        last_exit_code_ = exit_code;
                        last_runtime_status_json_.clear();
                        consecutive_ipc_misses_ = 0;
                    }
                    if (exit_intent.requested()) {
                        logger_.log("INFO", "Child requested exit; waiting for manual restart");
                        set_state("waiting_for_restart");
                        while (!should_stop() && !restart_requested_.exchange(false)) Sleep(100);
                        std::lock_guard lock(mu_);
                        restart_tracker_.reset();
                        break;
                    }

                    logger_.log("ERROR", "Managed process exited unexpectedly (exit_code=" +
                                         std::to_string(exit_code) + ", uptime_ms=" + std::to_string(uptime) + ")");

                    fc::server::RestartDecision dec{};
                    {
                        std::lock_guard<std::mutex> lk(mu_);
                        dec = restart_tracker_.record_unexpected_exit(GetTickCount64(), uptime);
                    }
                    if (!dec.should_restart) {
                        logger_.log("ERROR", "Entering crash_loop_stopped: " + dec.reason);
                        set_state("crash_loop_stopped", dec.reason);
                        crash_loop_stopped_.store(true, std::memory_order_release);
                    } else {
                        logger_.log("WARN", "Scheduling restart: " + dec.reason);
                        set_state("backoff");
                        sleep_interruptible_ms(dec.backoff_ms);
                    }
                    break;
                }

                const ULONGLONG now = GetTickCount64();
                if (now >= next_health_ms) {
                    uint32_t interval_ms = 5000;
                    {
                        std::lock_guard<std::mutex> lk(mu_);
                        interval_ms = cfg_.health_interval_ms;
                    }
                    next_health_ms = now + interval_ms;
                    std::string status_raw;
                    if (fc::pipe::call(wpipe, R"({"jsonrpc":"2.0","id":1,"method":"status","params":{}})", status_raw, 2000, nullptr, pid) &&
                        fc::server::check_status(status_raw, config.instance_id, pid) == fc::server::Readiness::Ready) {
                        std::lock_guard<std::mutex> lk(mu_);
                        last_runtime_status_json_ = std::move(status_raw);
                        consecutive_ipc_misses_ = 0;
                    } else {
                        std::lock_guard<std::mutex> lk(mu_);
                        ++consecutive_ipc_misses_;
                    }
                }
            }
        }

        if (hProc) {
            stop_managed_instance(hProc, pid, runtime_pipe);
        }
        set_state("stopped");
    }

    std::string handle_control_rpc(std::string_view req_payload, bool http = false) {
        fc::json::RpcRequest req{};
        if (!fc::json::parse_rpc_request(req_payload, req)) {
            return rpc_err("null", -32700, "Invalid JSON-RPC request");
        }

        if (http && req.method != "daemon.status" && (cfg_.control_api.auth_token.empty() ||
            (req.method != "daemon.stop" && req.method != "daemon.restart"))) {
            return rpc_err(req.id_raw, -32601, "Method not available over HTTP");
        }
        if (req.method == "daemon.status") {
            std::lock_guard<std::mutex> lk(mu_);
            const uint64_t uptime_ms = GetTickCount64() - started_tick_ms_;
            std::ostringstream oss;
            oss << "{\"ok\":true"
                << ",\"instance_id\":" << fc::json::quote(cfg_.instance_id)
                << ",\"state\":" << fc::json::quote(state_)
                << ",\"daemon_pid\":" << GetCurrentProcessId()
                << ",\"daemon_uptime_ms\":" << uptime_ms
                << ",\"child_pid\":" << child_pid_
                << ",\"runtime_pipe\":" << fc::json::quote(runtime_pipe_)
                << ",\"launch_count\":" << launch_count_
                << ",\"total_restarts\":" << restart_tracker_.total_restarts()
                << ",\"last_exit_code\":" << last_exit_code_
                << ",\"consecutive_ipc_misses\":" << consecutive_ipc_misses_
                << ",\"last_error\":" << fc::json::quote(last_error_)
                << ",\"log_path\":" << fc::json::quote(wide_to_utf8(logger_.current_path().wstring()));
            if (!last_runtime_status_json_.empty()) {
                oss << ",\"runtime_status\":" << last_runtime_status_json_;
            } else {
                oss << ",\"runtime_status\":null";
            }
            oss << "}";
            return rpc_ok(req.id_raw, oss.str());
        }

        if (req.method == "daemon.stop") {
            logger_.log("INFO", "Graceful stop requested via control API");
            shutdown_requested_.store(true, std::memory_order_release);
            return rpc_ok(req.id_raw, R"({"ok":true,"stopping":true})");
        }

        if (req.method == "daemon.restart") {
            restart_requested_.store(true, std::memory_order_release);
            return rpc_ok(req.id_raw, R"({"ok":true,"restarting":true})");
        }

        if (req.method == "daemon.reload_config") {
            std::string raw;
            if (!read_file_text(config_path_, raw)) {
                return rpc_err(req.id_raw, -32001, "Failed to read config file");
            }
            fc::server::ServerConfig next{};
            std::string err;
            if (!fc::server::parse_server_config_json(raw, config_path_.parent_path(), next, err, fc::install_root(current_exe_dir()))) {
                return rpc_err(req.id_raw, -32002, "Config validation failed: " + err);
            }
            {
                std::lock_guard<std::mutex> lk(mu_);
                cfg_.restart = next.restart;
                cfg_.health_interval_ms = next.health_interval_ms;
                cfg_.on_ready_ipc = next.on_ready_ipc;
                cfg_.on_stop_ipc = next.on_stop_ipc;
                cfg_.extra_args = next.extra_args;
                cfg_.force_launch = next.force_launch;
                restart_tracker_.update_policy(cfg_.restart);
            }
            logger_.log("INFO", "Reloaded server configuration via control API");
            return rpc_ok(req.id_raw, R"({"ok":true,"reloaded":true})");
        }

        if (req.method == "runtime.ipc") {
            std::string method;
            if (!fc::json::extract_string_param(req.params_raw, "method", method) || method.empty()) {
                return rpc_err(req.id_raw, -32602, "runtime.ipc requires non-empty string param 'method'");
            }
            std::string inner_params = "{}";
            if (fc::json::extract_raw_param(req.params_raw, "params", inner_params)) {
                if (inner_params.empty() || inner_params[0] != '{') {
                    return rpc_err(req.id_raw, -32602, "runtime.ipc 'params' must be a JSON object");
                }
            } else {
                inner_params = "{}";
            }

            DWORD pid = 0;
            std::string rpipe;
            {
                std::lock_guard<std::mutex> lk(mu_);
                pid = child_pid_;
                rpipe = runtime_pipe_;
            }
            if (rpipe.empty()) {
                return rpc_err(req.id_raw, -32010, "Managed runtime instance is not currently running");
            }

            const std::string fwd = "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":" + fc::json::quote(method) +
                                    ",\"params\":" + inner_params + "}";
            std::string resp;
            if (!fc::pipe::call(utf8_to_wide(rpipe), fwd, resp, 8000, nullptr, pid)) {
                return rpc_err(req.id_raw, -32011, "Failed to reach managed runtime pipe");
            }
            return rpc_ok(req.id_raw, resp);
        }

        return rpc_err(req.id_raw, -32601, "Unknown method: " + req.method);
    }

    void pipe_control_loop() {
        const std::wstring wpipe = utf8_to_wide(cfg_.control_api.pipe_name);
        while (!shutdown_requested_.load(std::memory_order_acquire)) {
            HANDLE hPipe = CreateNamedPipeW(
                wpipe.c_str(),
                PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED,
                PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
                4,
                65536,
                65536,
                1000,
                nullptr);
            if (hPipe == INVALID_HANDLE_VALUE) {
                Sleep(200);
                continue;
            }
            fc::pipe::Io io(hPipe);
            if (!io.accept(GetTickCount64() + 1000) || shutdown_requested_.load()) continue;
            std::string payload;
            if (!io.read(payload, GetTickCount64() + 3000)) continue;
            const auto response = handle_control_rpc(payload);
            io.write(response, GetTickCount64() + 3000);
        }
    }

    void send_http_response(SOCKET sock, int code, const char* status_text, std::string_view body) {
        std::ostringstream oss;
        oss << "HTTP/1.1 " << code << " " << status_text << "\r\n"
            << "Content-Type: application/json; charset=utf-8\r\n"
            << "Content-Length: " << body.size() << "\r\n"
            << "Connection: close\r\n\r\n"
            << body;
        const std::string raw = oss.str();
        size_t sent_total = 0;
        while (sent_total < raw.size()) {
            const int n = send(sock, raw.data() + sent_total, static_cast<int>(raw.size() - sent_total), 0);
            if (n <= 0) break;
            sent_total += static_cast<size_t>(n);
        }
    }

    void handle_http_client(SOCKET client) {
        DWORD timeout = 5000;
        setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeout), sizeof(timeout));
        setsockopt(client, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&timeout), sizeof(timeout));

        std::string req;
        char buf[4096];
        size_t header_end = std::string::npos;
        size_t content_length = 0;
        const auto deadline = GetTickCount64() + timeout;
        while (req.size() < kMaxHttpBodyBytes + 16384u && !should_stop() && GetTickCount64() < deadline) {
            const int n = recv(client, buf, sizeof(buf), 0);
            if (n <= 0) break;
            req.append(buf, static_cast<size_t>(n));
            if (header_end == std::string::npos) {
                header_end = req.find("\r\n\r\n");
                if (header_end != std::string::npos) {
                    const std::string hdrs = req.substr(0, header_end);
                    std::istringstream iss(hdrs);
                    std::string line;
                    while (std::getline(iss, line)) {
                        if (!line.empty() && line.back() == '\r') line.pop_back();
                        const size_t colon = line.find(':');
                        if (colon == std::string::npos) continue;
                        std::string k = line.substr(0, colon);
                        for (char& c : k) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
                        if (k == "content-length") {
                            content_length = static_cast<size_t>(std::strtoull(line.substr(colon + 1).c_str(), nullptr, 10));
                        }
                    }
                    if (content_length > kMaxHttpBodyBytes) {
                        send_http_response(client, 413, "Payload Too Large", R"({"ok":false,"error":"payload_too_large"})");
                        closesocket(client);
                        return;
                    }
                }
            }
            if (header_end != std::string::npos && req.size() >= header_end + 4 + content_length) {
                break;
            }
        }

        if (header_end == std::string::npos || req.size() < header_end + 4 + content_length) {
            send_http_response(client, 400, "Bad Request", R"({"ok":false,"error":"malformed_http"})");
            closesocket(client);
            return;
        }

        const std::string header_block = req.substr(0, header_end);
        const std::string body = req.substr(header_end + 4, content_length);

        std::istringstream iss(header_block);
        std::string req_line;
        std::getline(iss, req_line);
        if (!req_line.empty() && req_line.back() == '\r') req_line.pop_back();

        std::string verb, path;
        {
            std::istringstream ls(req_line);
            ls >> verb >> path;
        }

        std::string auth_hdr;
        std::string line;
        while (std::getline(iss, line)) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            const size_t colon = line.find(':');
            if (colon == std::string::npos) continue;
            std::string k = line.substr(0, colon);
            for (char& c : k) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            if (k == "authorization") {
                auth_hdr = line.substr(colon + 1);
            }
        }

        // Enforce bearer auth whenever an auth_token is configured.
        if (!cfg_.control_api.auth_token.empty()) {
            std::string supplied;
            if (!fc::server::extract_bearer_token(auth_hdr, supplied) ||
                !fc::server::constant_time_equals(supplied, cfg_.control_api.auth_token)) {
                send_http_response(client, 401, "Unauthorized", R"({"ok":false,"error":"unauthorized"})");
                closesocket(client);
                return;
            }
        }

        if (verb == "GET" && path == "/health") {
            const std::string resp = handle_control_rpc(R"({"jsonrpc":"2.0","id":1,"method":"daemon.status","params":{}})");
            send_http_response(client, 200, "OK", resp);
        } else if (verb == "POST" && path == "/rpc") {
            const std::string resp = handle_control_rpc(body, true);
            send_http_response(client, 200, "OK", resp);
        } else {
            send_http_response(client, 404, "Not Found", R"({"ok":false,"error":"not_found"})");
        }
        closesocket(client);
    }

    void tcp_control_loop() {
        WSADATA wsa{};
        if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
            logger_.log("ERROR", "WSAStartup failed; TCP control API unavailable");
            return;
        }

        addrinfo hints{};
        hints.ai_family = AF_UNSPEC;
        hints.ai_socktype = SOCK_STREAM;
        hints.ai_flags = AI_PASSIVE;

        const std::string port_str = std::to_string(cfg_.control_api.tcp_port);
        addrinfo* res = nullptr;
        if (getaddrinfo(cfg_.control_api.tcp_bind.c_str(), port_str.c_str(), &hints, &res) != 0 || !res) {
            logger_.log("ERROR", "TCP control API getaddrinfo failed for " + cfg_.control_api.tcp_bind);
            WSACleanup();
            return;
        }

        SOCKET listen_sock = INVALID_SOCKET;
        for (addrinfo* rp = res; rp != nullptr; rp = rp->ai_next) {
            SOCKET s = socket(rp->ai_family, rp->ai_socktype, rp->ai_protocol);
            if (s == INVALID_SOCKET) continue;
            int one = 1;
            setsockopt(s, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&one), sizeof(one));
            if (bind(s, rp->ai_addr, static_cast<int>(rp->ai_addrlen)) == 0 && listen(s, 16) == 0) {
                listen_sock = s;
                break;
            }
            closesocket(s);
        }
        freeaddrinfo(res);

        if (listen_sock == INVALID_SOCKET) {
            logger_.log("ERROR", "TCP control API failed to bind " + cfg_.control_api.tcp_bind + ":" + port_str);
            WSACleanup();
            return;
        }

        listen_sock_.store(listen_sock, std::memory_order_release);
        logger_.log("INFO", "TCP HTTP control API listening on " + cfg_.control_api.tcp_bind + ":" + port_str +
                            (cfg_.control_api.auth_token.empty() ? " (loopback no-auth)" : " (bearer auth enabled)"));

        while (!shutdown_requested_.load(std::memory_order_acquire)) {
            SOCKET client = accept(listen_sock, nullptr, nullptr);
            if (client == INVALID_SOCKET) {
                if (shutdown_requested_.load(std::memory_order_acquire)) break;
                Sleep(50);
                continue;
            }
            handle_http_client(client);
        }

        const SOCKET s = listen_sock_.exchange(INVALID_SOCKET, std::memory_order_acq_rel);
        if (s != INVALID_SOCKET) closesocket(s);
        WSACleanup();
    }

    void wake_control_servers() {
        // Wake ConnectNamedPipe with a dummy client open.
        const std::wstring wpipe = utf8_to_wide(cfg_.control_api.pipe_name);
        HANDLE h = CreateFileW(wpipe.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
        if (h != INVALID_HANDLE_VALUE) CloseHandle(h);

        // Wake blocking accept() on TCP listener.
        const SOCKET s = listen_sock_.exchange(INVALID_SOCKET, std::memory_order_acq_rel);
        if (s != INVALID_SOCKET) closesocket(s);
    }

    fs::path                   config_path_;
    fc::server::ServerConfig   cfg_;
    std::vector<fc::server::IpcHookCommand> stop_hooks_;
    fc::server::RestartTracker restart_tracker_;
    fc::server::RotatingFileLogger logger_;
    fs::path                   launcher_exe_;
    fs::path                   runtime_dll_;

    std::atomic<bool>          shutdown_requested_{false};
    std::atomic<bool>          restart_requested_{false};
    std::atomic<bool>          crash_loop_stopped_{false};
    std::atomic<SOCKET>        listen_sock_{INVALID_SOCKET};

    mutable std::mutex         mu_;
    std::string                state_ = "starting";
    DWORD                      child_pid_ = 0;
    std::string                runtime_pipe_;
    std::string                last_runtime_status_json_;
    std::string                last_error_;
    uint32_t                   launch_count_ = 0;
    DWORD                      last_exit_code_ = 0;
    uint32_t                   consecutive_ipc_misses_ = 0;
    uint64_t                   started_tick_ms_ = 0;
};

void print_usage() {
    std::cout << "Frost Compose Dedicated Server Supervisor (fc_server)\n"
              << "Usage:\n"
              << "  fc_server init-config --out <server.json> [--instance-id <id>] [--datapack-dir <dir>] [--game-assets-dir <dir>] [--force]\n"
              << "  fc_server validate --config <server.json> [--json]\n"
              << "  fc_server run --config <server.json>\n"
              << "  fc_server ctl <status|restart|stop|reload|ipc> [--pipe <daemon-pipe>] [--method <m>] [--params <json>]\n";
}

} // namespace

int main(int argc, char** argv) {
    (void)argc;
    (void)argv;
    int wargc = 0;
    LPWSTR* wargv = CommandLineToArgvW(GetCommandLineW(), &wargc);
    if (!wargv || wargc < 2) {
        if (wargv) LocalFree(wargv);
        print_usage();
        return 1;
    }

    std::vector<std::string> args;
    args.reserve(static_cast<size_t>(wargc - 1));
    for (int i = 1; i < wargc; ++i) {
        args.push_back(wide_to_utf8(wargv[i]));
    }
    LocalFree(wargv);

    const std::string& cmd = args[0];

    if (cmd == "init-config") {
        fs::path out_path = L"server.json";
        std::string instance_id = "server-01";
        std::string datapack_dir;
        std::string game_assets_dir;
        bool force = false;
        for (size_t i = 1; i < args.size(); ++i) {
            if (args[i] == "--out" && i + 1 < args.size()) out_path = utf8_to_wide(args[++i]);
            else if (args[i] == "--instance-id" && i + 1 < args.size()) instance_id = args[++i];
            else if (args[i] == "--datapack-dir" && i + 1 < args.size()) datapack_dir = args[++i];
            else if (args[i] == "--game-assets-dir" && i + 1 < args.size()) game_assets_dir = args[++i];
            else if (args[i] == "--force") force = true;
            else {
                std::cerr << "[ERROR] Unknown init-config argument: " << args[i] << "\n";
                return 1;
            }
        }
        std::error_code ec;
        if (fs::exists(out_path, ec) && !force) {
            std::cerr << "[ERROR] Output config already exists (pass --force to overwrite): "
                      << wide_to_utf8(out_path.wstring()) << "\n";
            return 1;
        }
        if (out_path.has_parent_path()) {
            fs::create_directories(out_path.parent_path(), ec);
        }
        const std::string json = fc::server::format_example_server_config_json(instance_id, datapack_dir, game_assets_dir);
        std::ofstream ofs(out_path, std::ios::binary | std::ios::trunc);
        if (!ofs.is_open()) {
            std::cerr << "[ERROR] Cannot write config file: " << wide_to_utf8(out_path.wstring()) << "\n";
            return 1;
        }
        ofs.write(json.data(), static_cast<std::streamsize>(json.size()));
        std::cout << "[OK] Wrote server config template to " << wide_to_utf8(out_path.wstring()) << "\n";
        return 0;
    }

    if (cmd == "validate" || cmd == "run") {
        fs::path cfg_path;
        bool json_out = false;
        for (size_t i = 1; i < args.size(); ++i) {
            if (args[i] == "--config" && i + 1 < args.size()) cfg_path = utf8_to_wide(args[++i]);
            else if (args[i] == "--json" && cmd == "validate") json_out = true;
            else {
                std::cerr << "[ERROR] Unknown argument: " << args[i] << "\n";
                return 1;
            }
        }
        if (cfg_path.empty()) {
            std::cerr << "[ERROR] Require --config <server.json>\n";
            return 1;
        }
        std::error_code ec;
        const fs::path abs_cfg = fs::weakly_canonical(cfg_path, ec);
        const fs::path cfg_file = ec ? cfg_path : abs_cfg;
        std::string raw;
        if (!read_file_text(cfg_file, raw)) {
            if (json_out) std::cout << "{\"ok\":false,\"error\":\"cannot_read_config\"}\n";
            else std::cerr << "[ERROR] Cannot read config file: " << wide_to_utf8(cfg_file.wstring()) << "\n";
            return 1;
        }
        fc::server::ServerConfig cfg{};
        std::string err;
        if (!fc::server::parse_server_config_json(raw, cfg_file.parent_path(), cfg, err, fc::install_root(current_exe_dir()))) {
            if (json_out) std::cout << "{\"ok\":false,\"error\":" << fc::json::quote(err) << "}\n";
            else std::cerr << "[ERROR] Invalid server config: " << err << "\n";
            return 1;
        }
        if (cmd == "validate") {
            if (json_out) {
                std::cout << "{\"ok\":true"
                          << ",\"instance_id\":" << fc::json::quote(cfg.instance_id)
                          << ",\"control_pipe\":" << fc::json::quote(cfg.control_api.pipe_name)
                          << ",\"tcp_enabled\":" << (cfg.control_api.tcp_enabled ? "true" : "false")
                          << ",\"on_ready_ipc_count\":" << cfg.on_ready_ipc.size()
                          << ",\"on_stop_ipc_count\":" << cfg.on_stop_ipc.size()
                          << "}\n";
            } else {
                std::cout << "[OK] Config valid: instance_id=" << cfg.instance_id
                          << " control_pipe=" << cfg.control_api.pipe_name << "\n";
            }
            return 0;
        }

        SetConsoleCtrlHandler(console_ctrl_handler, TRUE);
        ServerSupervisor sup(cfg_file, std::move(cfg));
        return sup.run();
    }

    if (cmd == "ctl") {
        if (args.size() < 2) {
            std::cerr << "[ERROR] Specify ctl action: status | restart | stop | reload | ipc\n";
            return 1;
        }
        const std::string action = args[1];
        std::wstring pipe = kDefaultDaemonPipe;
        std::string ipc_method;
        std::string ipc_params = "{}";
        for (size_t i = 2; i < args.size(); ++i) {
            if (args[i] == "--pipe" && i + 1 < args.size()) pipe = utf8_to_wide(args[++i]);
            else if (args[i] == "--method" && i + 1 < args.size()) ipc_method = args[++i];
            else if (args[i] == "--params" && i + 1 < args.size()) ipc_params = args[++i];
            else {
                std::cerr << "[ERROR] Unknown ctl argument: " << args[i] << "\n";
                return 1;
            }
        }

        std::string req;
        if (action == "status") req = R"({"jsonrpc":"2.0","id":1,"method":"daemon.status","params":{}})";
        else if (action == "restart") req = R"({"jsonrpc":"2.0","id":1,"method":"daemon.restart","params":{}})";
        else if (action == "stop") req = R"({"jsonrpc":"2.0","id":1,"method":"daemon.stop","params":{}})";
        else if (action == "reload") req = R"({"jsonrpc":"2.0","id":1,"method":"daemon.reload_config","params":{}})";
        else if (action == "ipc") {
            if (ipc_method.empty()) {
                std::cerr << "[ERROR] ctl ipc requires --method <method_name>\n";
                return 1;
            }
            req = "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"runtime.ipc\",\"params\":{\"method\":" +
                  fc::json::quote(ipc_method) + ",\"params\":" + ipc_params + "}}";
        } else {
            std::cerr << "[ERROR] Unknown ctl action: " << action << "\n";
            return 1;
        }

        std::string resp;
        if (!fc::pipe::call(pipe, req, resp, 12000)) {
            std::cerr << "[ERROR] Failed to contact fc_server control pipe: " << wide_to_utf8(pipe) << "\n";
            return 1;
        }
        std::cout << resp << "\n";
        std::string result, forwarded;
        if (!fc::server::rpc_succeeded(resp, 1, result)) return 2;
        return action == "ipc" && !fc::server::rpc_succeeded(result, 1, forwarded) ? 2 : 0;
    }

    print_usage();
    return 1;
}
