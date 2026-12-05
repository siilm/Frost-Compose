#pragma once

#include <atomic>
#include <cstdint>
#include <deque>
#include <functional>
#include <future>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>

namespace fc::ipc {

constexpr uint32_t kMaxMessageBytes = 4u * 1024u * 1024u; // 4 MiB hard cap (Level 2 Section 2.4)
constexpr const wchar_t* kDefaultPipeName = LR"(\\.\pipe\FrostCompose)";

/*
 * Thread-safe command queue for engine-thread execution (M1+ Havok/Render/World safety).
 * IPC worker thread enqueues work; engine tick hook calls drain().
 */
class EngineCommandQueue {
public:
    template <typename Fn>
    auto enqueue(Fn&& fn) -> std::future<decltype(fn())> {
        using Ret = decltype(fn());
        auto task = std::make_shared<std::packaged_task<Ret()>>(std::forward<Fn>(fn));
        auto fut = task->get_future();
        {
            std::lock_guard<std::mutex> lk(mu_);
            queue_.push_back([task]() { (*task)(); });
        }
        return fut;
    }

    size_t drain(size_t max_tasks = 64) {
        size_t executed = 0;
        while (executed < max_tasks) {
            std::function<void()> fn;
            {
                std::lock_guard<std::mutex> lk(mu_);
                if (queue_.empty()) break;
                fn = std::move(queue_.front());
                queue_.pop_front();
            }
            if (fn) {
                fn();
            }
            ++executed;
        }
        return executed;
    }

private:
    std::mutex                        mu_;
    std::deque<std::function<void()>> queue_;
};

/*
 * Named Pipe JSON-RPC 2.0 server:
 * - Framing: 4-byte LE unsigned length prefix + UTF-8 JSON payload (max 4 MiB).
 * - Runs exclusively on a dedicated background worker thread with overlapped I/O
 *   so stop() never deadlocks waiting for a client connection.
 */
class PipeServer {
public:
    // Handler receives raw params JSON and returns raw result JSON (or sets error_msg on failure).
    using MethodHandler = std::function<bool(const std::string& params_json,
                                             std::string& out_result_json,
                                             std::string& out_error_msg)>;

    PipeServer() = default;
    ~PipeServer();

    PipeServer(const PipeServer&) = delete;
    PipeServer& operator=(const PipeServer&) = delete;

    void register_method(const std::string& name, MethodHandler handler);

    bool start(const std::wstring& pipe_name = kDefaultPipeName);
    void stop();
    bool is_running() const noexcept { return running_.load(std::memory_order_acquire); }
    std::wstring pipe_name() const { return pipe_name_; }

    EngineCommandQueue& engine_queue() noexcept { return engine_queue_; }

private:
    void worker_loop();
    void handle_client(void* pipe_handle, void* io_event);
    std::string dispatch_request(const std::string& payload);

    std::wstring pipe_name_;
    std::atomic<bool> running_{false};
    void* stop_event_ = nullptr; // Win32 HANDLE
    std::thread worker_;

    mutable std::mutex mu_;
    std::unordered_map<std::string, MethodHandler> methods_;
    EngineCommandQueue engine_queue_;
};

/* Helper client for tests and launcher CLI: sends one framed JSON-RPC 2.0 request and reads one response. */
bool send_pipe_rpc(const std::wstring& pipe_name,
                   const std::string& request_json,
                   std::string& out_response_json,
                   uint32_t timeout_ms = 5000);

} // namespace fc::ipc
