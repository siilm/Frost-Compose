#pragma once

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace fc::bf1::lsx {

struct NativeLsxConfig {
    std::string  player_name        = "FC_Player";
    uint64_t     persona_id         = 0;             // 0 => deterministic PID-derived unique 64-bit ID
    uint64_t     user_id            = 0;             // 0 => deterministic PID-derived unique 64-bit ID
    std::string  language           = "zh_CN";
    std::string  content_id         = "1026023";
};

struct NativeLsxStats {
    bool     running              = false;
    uint16_t listen_port          = 0;
    uint32_t connections_accepted = 0;
    uint32_t requests_handled     = 0;
    int64_t  ready_qpc            = 0;
    int64_t  first_accept_qpc     = 0;
    uint64_t persona_id           = 0;
    uint64_t user_id              = 0;
    std::string player_name;
};

/*
 * White-box C++20 Origin LSX v3 TCP Server (replaces closed-source 2042LSX.dll).
 * - Binds 127.0.0.1:0 (OS dynamic ephemeral port) so multiple BF1 instances never collide.
 * - Supports configurable PlayerName / PersonaId / UserId per instance for dual-open LAN.
 * - Implements the NUL-terminated XML + AES-128-ECB/PKCS#7 local platform protocol.
 */
class NativeLsxServer {
public:
    NativeLsxServer() = default;
    ~NativeLsxServer();

    NativeLsxServer(const NativeLsxServer&) = delete;
    NativeLsxServer& operator=(const NativeLsxServer&) = delete;

    bool start(const NativeLsxConfig& cfg, std::string& out_error);
    void stop();

    uint16_t port() const { return listen_port_.load(std::memory_order_acquire); }
    bool is_running() const { return running_.load(std::memory_order_acquire); }
    NativeLsxStats stats() const;

    // Pure XML request handler exposed for deterministic unit testing.
    std::string build_response_xml(const std::string& request_xml);

private:
    void accept_loop();
    void handle_client(uintptr_t client_sock_raw);
    void register_client_socket(uintptr_t sock_raw);
    void unregister_client_socket(uintptr_t sock_raw);

    NativeLsxConfig        cfg_{};
    bool                   wsa_started_ = false;
    uintptr_t              listen_sock_ = static_cast<uintptr_t>(~0ULL);
    std::atomic<uint16_t>  listen_port_{0};
    std::atomic<bool>      running_{false};
    std::atomic<bool>      stop_requested_{false};
    std::atomic<uint32_t>  connections_accepted_{0};
    std::atomic<uint32_t>  requests_handled_{0};
    std::atomic<int64_t>   ready_qpc_{0};
    std::atomic<int64_t>   first_accept_qpc_{0};
    std::mutex             cfg_mtx_;

    std::thread            accept_thread_;
    mutable std::mutex     clients_mtx_;
    std::vector<uintptr_t> active_client_socks_;
    std::vector<std::thread> client_threads_;
};

} // namespace fc::bf1::lsx
