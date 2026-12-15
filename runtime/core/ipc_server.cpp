#include "core/ipc_server.hpp"
#include "core/json_mini.hpp"
#include "core/log.hpp"
#include "core/pe_info.hpp"

#include <windows.h>

#include <cstring>
#include <vector>

namespace fc::ipc {

namespace {

bool read_exact_overlapped(HANDLE hPipe, HANDLE hIoEvent, HANDLE hStopEvent, void* buf, uint32_t len) {
    uint8_t* dst = static_cast<uint8_t*>(buf);
    uint32_t remaining = len;

    while (remaining > 0) {
        ResetEvent(hIoEvent);
        OVERLAPPED ov{};
        ov.hEvent = hIoEvent;

        DWORD got = 0;
        const BOOL ok = ReadFile(hPipe, dst, remaining, &got, &ov);
        if (!ok) {
            const DWORD err = GetLastError();
            if (err != ERROR_IO_PENDING) {
                return false;
            }
            HANDLE waits[2] = {hIoEvent, hStopEvent};
            const DWORD w = WaitForMultipleObjects(2, waits, FALSE, INFINITE);
            if (w != WAIT_OBJECT_0) {
                CancelIoEx(hPipe, &ov);
                return false;
            }
            if (!GetOverlappedResult(hPipe, &ov, &got, FALSE)) {
                return false;
            }
        }
        if (got == 0) {
            return false;
        }
        dst += got;
        remaining -= got;
    }
    return true;
}

bool write_exact_overlapped(HANDLE hPipe, HANDLE hIoEvent, HANDLE hStopEvent, const void* buf, uint32_t len) {
    const uint8_t* src = static_cast<const uint8_t*>(buf);
    uint32_t remaining = len;

    while (remaining > 0) {
        ResetEvent(hIoEvent);
        OVERLAPPED ov{};
        ov.hEvent = hIoEvent;

        DWORD sent = 0;
        const BOOL ok = WriteFile(hPipe, src, remaining, &sent, &ov);
        if (!ok) {
            const DWORD err = GetLastError();
            if (err != ERROR_IO_PENDING) {
                return false;
            }
            HANDLE waits[2] = {hIoEvent, hStopEvent};
            const DWORD w = WaitForMultipleObjects(2, waits, FALSE, INFINITE);
            if (w != WAIT_OBJECT_0) {
                CancelIoEx(hPipe, &ov);
                return false;
            }
            if (!GetOverlappedResult(hPipe, &ov, &sent, FALSE)) {
                return false;
            }
        }
        if (sent == 0) {
            return false;
        }
        src += sent;
        remaining -= sent;
    }
    return true;
}

bool read_exact_sync(HANDLE hPipe, void* buf, uint32_t len) {
    uint8_t* dst = static_cast<uint8_t*>(buf);
    uint32_t remaining = len;
    while (remaining > 0) {
        DWORD got = 0;
        if (!ReadFile(hPipe, dst, remaining, &got, nullptr) || got == 0) {
            return false;
        }
        dst += got;
        remaining -= got;
    }
    return true;
}

bool write_exact_sync(HANDLE hPipe, const void* buf, uint32_t len) {
    const uint8_t* src = static_cast<const uint8_t*>(buf);
    uint32_t remaining = len;
    while (remaining > 0) {
        DWORD sent = 0;
        if (!WriteFile(hPipe, src, remaining, &sent, nullptr) || sent == 0) {
            return false;
        }
        src += sent;
        remaining -= sent;
    }
    return true;
}

} // namespace

PipeServer::~PipeServer() {
    stop();
}

namespace {

bool is_valid_ipc_token(const std::string& s) {
    if (s.empty() || s.size() > 64) return false;
    for (unsigned char c : s) {
        const bool ok = (c >= 'a' && c <= 'z') ||
                        (c >= 'A' && c <= 'Z') ||
                        (c >= '0' && c <= '9') ||
                        c == '_' || c == '-' || c == '.';
        if (!ok) return false;
    }
    return true;
}

std::string build_mod_ipc_key(const std::string& mod_id, const std::string& method_name) {
    std::string out = "mod:";
    out.reserve(4 + mod_id.size() + 1 + method_name.size());
    for (unsigned char c : mod_id) {
        out.push_back(static_cast<char>((c >= 'A' && c <= 'Z') ? (c - 'A' + 'a') : c));
    }
    out.push_back('.');
    out.append(method_name);
    return out;
}

} // namespace

void PipeServer::register_method(const std::string& name, MethodHandler handler) {
    std::lock_guard<std::mutex> lk(mu_);
    methods_[name] = std::move(handler);
}

bool PipeServer::register_mod_method(const std::string& mod_id,
                                     const std::string& method_name,
                                     MethodHandler handler) {
    if (!handler || !is_valid_ipc_token(mod_id) || !is_valid_ipc_token(method_name)) {
        return false;
    }
    const std::string full_key = build_mod_ipc_key(mod_id, method_name);
    std::lock_guard<std::mutex> lk(mu_);
    methods_[full_key] = std::move(handler);
    fc::log::info("ipc", "registered mod IPC handler", {
        {"mod", mod_id},
        {"method", full_key}
    });
    return true;
}

bool PipeServer::unregister_mod_method(const std::string& mod_id, const std::string& method_name) {
    if (!is_valid_ipc_token(mod_id) || !is_valid_ipc_token(method_name)) {
        return false;
    }
    const std::string full_key = build_mod_ipc_key(mod_id, method_name);
    std::lock_guard<std::mutex> lk(mu_);
    return methods_.erase(full_key) > 0;
}

size_t PipeServer::unregister_all_mod_methods(const std::string& mod_id) {
    if (!is_valid_ipc_token(mod_id)) {
        return 0;
    }
    std::string prefix = "mod:";
    for (unsigned char c : mod_id) {
        prefix.push_back(static_cast<char>((c >= 'A' && c <= 'Z') ? (c - 'A' + 'a') : c));
    }
    prefix.push_back('.');

    size_t removed = 0;
    std::lock_guard<std::mutex> lk(mu_);
    for (auto it = methods_.begin(); it != methods_.end();) {
        if (it->first.size() > prefix.size() &&
            it->first.compare(0, prefix.size(), prefix) == 0) {
            it = methods_.erase(it);
            ++removed;
        } else {
            ++it;
        }
    }
    return removed;
}

bool PipeServer::start(const std::wstring& pipe_name) {
    if (running_.load(std::memory_order_acquire)) {
        return true;
    }
    pipe_name_ = pipe_name;
    HANDLE hStop = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!hStop) {
        return false;
    }
    HANDLE hPipe = CreateNamedPipeW(
        pipe_name_.c_str(),
        PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED | FILE_FLAG_FIRST_PIPE_INSTANCE,
        PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT,
        PIPE_UNLIMITED_INSTANCES,
        64 * 1024,
        64 * 1024,
        0,
        nullptr
    );
    if (hPipe == INVALID_HANDLE_VALUE) {
        fc::log::error("ipc", "CreateNamedPipeW failed", {
            {"pipe", fc::pe::wide_to_utf8(pipe_name_)},
            {"err", std::to_string(GetLastError())}
        });
        CloseHandle(hStop);
        return false;
    }
    stop_event_ = hStop;
    initial_pipe_ = hPipe;
    running_.store(true, std::memory_order_release);
    worker_ = std::thread(&PipeServer::worker_loop, this);

    fc::log::info("ipc", "named pipe server started", {
        {"pipe", fc::pe::wide_to_utf8(pipe_name_)}
    });
    return true;
}

void PipeServer::stop() {
    if (!running_.exchange(false, std::memory_order_acq_rel)) {
        return;
    }
    if (stop_event_) {
        SetEvent(static_cast<HANDLE>(stop_event_));
    }
    if (worker_.joinable()) {
        worker_.join();
    }
    if (stop_event_) {
        CloseHandle(static_cast<HANDLE>(stop_event_));
        stop_event_ = nullptr;
    }
    fc::log::info("ipc", "named pipe server stopped");
}

void PipeServer::worker_loop() {
    HANDLE hStop = static_cast<HANDLE>(stop_event_);
    HANDLE hPipe = static_cast<HANDLE>(initial_pipe_);
    initial_pipe_ = nullptr;
    HANDLE hIoEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!hIoEvent || !hPipe || hPipe == INVALID_HANDLE_VALUE) {
        if (hPipe && hPipe != INVALID_HANDLE_VALUE) CloseHandle(hPipe);
        if (hIoEvent) CloseHandle(hIoEvent);
        running_.store(false, std::memory_order_release);
        return;
    }

    while (running_.load(std::memory_order_acquire)) {
        ResetEvent(hIoEvent);
        OVERLAPPED ov{};
        ov.hEvent = hIoEvent;

        BOOL connected = ConnectNamedPipe(hPipe, &ov);
        if (!connected) {
            const DWORD err = GetLastError();
            if (err == ERROR_PIPE_CONNECTED) {
                connected = TRUE;
            } else if (err == ERROR_IO_PENDING) {
                HANDLE waits[2] = {hIoEvent, hStop};
                const DWORD w = WaitForMultipleObjects(2, waits, FALSE, INFINITE);
                if (w == WAIT_OBJECT_0) {
                    DWORD dummy = 0;
                    connected = GetOverlappedResult(hPipe, &ov, &dummy, FALSE);
                } else {
                    CancelIoEx(hPipe, &ov);
                    break;
                }
            } else {
                if (WaitForSingleObject(hStop, 50) == WAIT_OBJECT_0) {
                    break;
                }
                continue;
            }
        }

        if (connected) {
            handle_client(hPipe, hIoEvent);
            FlushFileBuffers(hPipe);
            DisconnectNamedPipe(hPipe);
        }
    }

    CloseHandle(hPipe);
    CloseHandle(hIoEvent);
}

void PipeServer::handle_client(void* pipe_handle, void* io_event) {
    HANDLE hPipe = static_cast<HANDLE>(pipe_handle);
    HANDLE hIoEvent = static_cast<HANDLE>(io_event);
    HANDLE hStop = static_cast<HANDLE>(stop_event_);

    while (running_.load(std::memory_order_acquire)) {
        uint32_t msg_len = 0;
        if (!read_exact_overlapped(hPipe, hIoEvent, hStop, &msg_len, sizeof(msg_len))) {
            break;
        }

        if (msg_len == 0 || msg_len > kMaxMessageBytes) {
            fc::log::warn("ipc", "rejected out-of-bounds framed message", {
                {"len", std::to_string(msg_len)},
                {"max", std::to_string(kMaxMessageBytes)}
            });
            const std::string err_resp = fc::json::make_rpc_error("null", -32600, "Frame length out of bounds");
            const uint32_t resp_len = static_cast<uint32_t>(err_resp.size());
            write_exact_overlapped(hPipe, hIoEvent, hStop, &resp_len, sizeof(resp_len));
            write_exact_overlapped(hPipe, hIoEvent, hStop, err_resp.data(), resp_len);
            break;
        }

        std::string payload(msg_len, '\0');
        if (!read_exact_overlapped(hPipe, hIoEvent, hStop, payload.data(), msg_len)) {
            break;
        }

        const std::string resp = dispatch_request(payload);
        if (resp.size() > kMaxMessageBytes) {
            const std::string err_resp = fc::json::make_rpc_error("null", -32603, "Response exceeds 4 MiB limit");
            const uint32_t err_len = static_cast<uint32_t>(err_resp.size());
            write_exact_overlapped(hPipe, hIoEvent, hStop, &err_len, sizeof(err_len));
            write_exact_overlapped(hPipe, hIoEvent, hStop, err_resp.data(), err_len);
            continue;
        }

        const uint32_t resp_len = static_cast<uint32_t>(resp.size());
        if (!write_exact_overlapped(hPipe, hIoEvent, hStop, &resp_len, sizeof(resp_len))) {
            break;
        }
        if (!write_exact_overlapped(hPipe, hIoEvent, hStop, resp.data(), resp_len)) {
            break;
        }
    }
}

std::string PipeServer::dispatch_request(const std::string& payload) {
    fc::json::RpcRequest req;
    if (!fc::json::parse_rpc_request(payload, req)) {
        return fc::json::make_rpc_error("null", -32700, "Invalid JSON-RPC 2.0 request");
    }

    MethodHandler handler;
    {
        std::lock_guard<std::mutex> lk(mu_);
        auto it = methods_.find(req.method);
        if (it != methods_.end()) {
            handler = it->second;
        }
    }

    if (!handler) {
        return fc::json::make_rpc_error(req.id_raw, -32601, "Method not found: " + req.method);
    }

    std::string result_json;
    std::string err_msg;
    try {
        if (!handler(req.params_raw, result_json, err_msg)) {
            return fc::json::make_rpc_error(req.id_raw, -32000, err_msg.empty() ? "Handler failed" : err_msg);
        }
    } catch (...) {
        fc::log::error("ipc", "RPC handler threw", {{"method", req.method}});
        return fc::json::make_rpc_error(req.id_raw, -32603, "Handler threw");
    }

    return fc::json::make_rpc_ok(req.id_raw, result_json.empty() ? "null" : result_json);
}

bool send_pipe_rpc(const std::wstring& pipe_name,
                   const std::string& request_json,
                   std::string& out_response_json,
                   uint32_t timeout_ms) {
    out_response_json.clear();
    if (request_json.empty() || request_json.size() > kMaxMessageBytes) {
        return false;
    }

    HANDLE hPipe = INVALID_HANDLE_VALUE;
    const ULONGLONG deadline = GetTickCount64() + timeout_ms;
    while (true) {
        hPipe = CreateFileW(pipe_name.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
        if (hPipe != INVALID_HANDLE_VALUE) {
            break;
        }
        if (GetLastError() != ERROR_PIPE_BUSY || GetTickCount64() >= deadline) {
            return false;
        }
        WaitNamedPipeW(pipe_name.c_str(), 100);
    }

    const uint32_t req_len = static_cast<uint32_t>(request_json.size());
    bool ok = write_exact_sync(hPipe, &req_len, sizeof(req_len)) &&
              write_exact_sync(hPipe, request_json.data(), req_len);

    if (ok) {
        uint32_t resp_len = 0;
        if (read_exact_sync(hPipe, &resp_len, sizeof(resp_len)) && resp_len > 0 && resp_len <= kMaxMessageBytes) {
            out_response_json.resize(resp_len);
            ok = read_exact_sync(hPipe, out_response_json.data(), resp_len);
        } else {
            ok = false;
        }
    }

    CloseHandle(hPipe);
    return ok;
}

} // namespace fc::ipc
