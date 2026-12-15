#pragma once

#include "core/callback_owner.hpp"
#include <atomic>
#include <chrono>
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

enum class EngineTaskStatus : uint8_t {
    Completed = 0,
    TimedOut = 1,
    Invalidated = 2,
    QueueClosed = 3,
    QueueFull = 4,
    NotReady = 5,
    Failed = 6
};

inline const char* engine_task_status_to_string(EngineTaskStatus st) noexcept {
    switch (st) {
        case EngineTaskStatus::Completed:   return "completed";
        case EngineTaskStatus::TimedOut:    return "timed_out";
        case EngineTaskStatus::Invalidated: return "invalidated";
        case EngineTaskStatus::QueueClosed: return "queue_closed";
        case EngineTaskStatus::QueueFull:   return "queue_full";
        case EngineTaskStatus::NotReady:    return "not_ready";
        case EngineTaskStatus::Failed:      return "failed";
        default:                            return "unknown";
    }
}

template <typename T>
struct EngineTaskOutcome {
    EngineTaskStatus status = EngineTaskStatus::NotReady;
    T                value{};
};

template <>
struct EngineTaskOutcome<void> {
    EngineTaskStatus status = EngineTaskStatus::NotReady;
};

// At the deadline either the waiter prevents entry, or the consumer owns the
// borrowed arguments and the waiter must not free them until it returns.
struct TaskStart {
    std::atomic_flag claimed{};
    bool claim() { return !claimed.test_and_set(std::memory_order_acq_rel); }
};

struct EngineQueueStats {
    size_t   pending_count = 0;
    uint64_t generation = 0;
    uint64_t total_enqueued = 0;
    uint64_t total_executed = 0;
    uint64_t total_expired = 0;
    uint64_t total_invalidated = 0;
    uint64_t total_rejected = 0;
    bool     closed = false;
    bool     has_consumer = false;
};

/*
 * Thread-safe single-consumer bounded command queue for engine-thread execution:
 * - Only one consumer (EngineTickPump) may own drain() at a time.
 * - Each drain() is bounded by both task count and microsecond time budget.
 * - Tasks carry an optional deadline and level/session generation; expired or
 *   invalidated tasks are skipped without invoking their callback body so stale
 *   tasks never touch destroyed level/entity pointers.
 */
class EngineCommandQueue {
public:
    static constexpr size_t   kDefaultMaxPending = 512;
    static constexpr uint32_t kDefaultTaskTimeoutMs = 5000;
    static constexpr uint64_t kDefaultDrainBudgetUs = 4000;

    explicit EngineCommandQueue(size_t max_pending = kDefaultMaxPending)
        : max_pending_(max_pending == 0 ? kDefaultMaxPending : max_pending) {}

    bool acquire_consumer(const void* owner) noexcept {
        if (!owner) return false;
        const void* expected = nullptr;
        return consumer_owner_.compare_exchange_strong(expected, owner, std::memory_order_acq_rel);
    }

    void release_consumer(const void* owner) noexcept {
        const void* expected = owner;
        consumer_owner_.compare_exchange_strong(expected, nullptr, std::memory_order_acq_rel);
    }

    bool has_consumer() const noexcept {
        return consumer_owner_.load(std::memory_order_acquire) != nullptr;
    }

    void reset_open() {
        std::lock_guard<std::mutex> lk(mu_);
        closed_ = false;
    }

    uint64_t current_generation() const noexcept {
        return generation_.load(std::memory_order_acquire);
    }

    // Invalidates all queued generation-bound tasks (called on level transition or session reset).
    uint64_t advance_generation() {
        const uint64_t next_gen = generation_.fetch_add(1, std::memory_order_acq_rel) + 1;
        std::deque<PendingTask> invalidated;
        {
            std::lock_guard<std::mutex> lk(mu_);
            std::deque<PendingTask> kept;
            while (!queue_.empty()) {
                PendingTask t = std::move(queue_.front());
                queue_.pop_front();
                if (t.bind_generation && t.generation != next_gen) {
                    ++total_invalidated_;
                    invalidated.push_back(std::move(t));
                } else {
                    kept.push_back(std::move(t));
                }
            }
            queue_.swap(kept);
        }
        for (auto& t : invalidated) {
            if (t.cancel) {
                t.cancel(EngineTaskStatus::Invalidated);
            }
        }
        return next_gen;
    }

    // Closes the queue and resolves every pending waiter with QueueClosed without running callbacks.
    size_t close_and_fail_pending() {
        std::deque<PendingTask> dropped;
        {
            std::lock_guard<std::mutex> lk(mu_);
            closed_ = true;
            dropped.swap(queue_);
            total_invalidated_ += dropped.size();
        }
        for (auto& t : dropped) {
            if (t.cancel) {
                t.cancel(EngineTaskStatus::QueueClosed);
            }
        }
        return dropped.size();
    }

    EngineQueueStats stats() const {
        std::lock_guard<std::mutex> lk(mu_);
        EngineQueueStats s{};
        s.pending_count = queue_.size();
        s.generation = generation_.load(std::memory_order_acquire);
        s.total_enqueued = total_enqueued_;
        s.total_executed = total_executed_;
        s.total_expired = total_expired_;
        s.total_invalidated = total_invalidated_;
        s.total_rejected = total_rejected_;
        s.closed = closed_;
        s.has_consumer = consumer_owner_.load(std::memory_order_acquire) != nullptr;
        return s;
    }

    void cancel_owner(const std::shared_ptr<core::CallbackOwner>& owner) {
        if (!owner) return;
        std::lock_guard lock(mu_);
        std::erase_if(queue_, [&](PendingTask& t) {
            if (t.owner != owner) return false;
            ++total_invalidated_;
            t.cancel(EngineTaskStatus::Invalidated);
            return true;
        });
    }

    template <typename Fn>
    auto enqueue(Fn&& fn,
                 uint32_t timeout_ms = kDefaultTaskTimeoutMs,
                 bool bind_generation = true,
                 std::shared_ptr<core::CallbackOwner> owner = {},
                 std::shared_ptr<TaskStart> start = {}) -> std::future<EngineTaskOutcome<decltype(fn())>> {
        using Ret = decltype(fn());
        using Outcome = EngineTaskOutcome<Ret>;
        auto prom = std::make_shared<std::promise<Outcome>>();
        auto fut = prom->get_future();

        const auto now = std::chrono::steady_clock::now();
        const auto deadline = (timeout_ms == 0)
            ? std::chrono::steady_clock::time_point::max()
            : (now + std::chrono::milliseconds(timeout_ms));

        PendingTask task{};
        task.owner = std::move(owner);
        task.start = std::move(start);
        task.bind_generation = bind_generation;
        task.deadline = deadline;

        auto fn_ptr = std::make_shared<std::decay_t<Fn>>(std::forward<Fn>(fn));
        task.run = [fn_ptr, prom]() {
            Outcome out{};
            out.status = EngineTaskStatus::Completed;
            if constexpr (!std::is_void_v<Ret>) {
                out.value = (*fn_ptr)();
            } else {
                (*fn_ptr)();
            }
            prom->set_value(std::move(out));
        };
        task.cancel = [prom](EngineTaskStatus st) {
            Outcome out{};
            out.status = st;
            prom->set_value(std::move(out));
        };

        EngineTaskStatus reject_status = EngineTaskStatus::Completed;
        {
            std::lock_guard<std::mutex> lk(mu_);
            if (closed_) {
                ++total_rejected_;
                reject_status = EngineTaskStatus::QueueClosed;
            } else if (queue_.size() >= max_pending_) {
                ++total_rejected_;
                reject_status = EngineTaskStatus::QueueFull;
            } else {
                task.generation = generation_.load(std::memory_order_acquire);
                queue_.push_back(std::move(task));
                ++total_enqueued_;
            }
        }

        if (reject_status != EngineTaskStatus::Completed) {
            Outcome out{};
            out.status = reject_status;
            prom->set_value(std::move(out));
        }
        return fut;
    }

    size_t drain(size_t max_tasks = 16,
                 uint64_t max_budget_us = kDefaultDrainBudgetUs,
                 const void* consumer_owner = nullptr) {
        const void* active_owner = consumer_owner_.load(std::memory_order_acquire);
        if (active_owner != nullptr && consumer_owner != active_owner) {
            return 0;
        }
        if (draining_.exchange(true, std::memory_order_acq_rel)) {
            return 0;
        }
        struct DrainGuard {
            std::atomic<bool>& flag;
            ~DrainGuard() { flag.store(false, std::memory_order_release); }
        } guard{draining_};

        const auto start = std::chrono::steady_clock::now();
        size_t executed = 0;
        for (size_t processed = 0; processed < max_tasks; ++processed) {
            if (processed && max_budget_us &&
                std::chrono::steady_clock::now() - start >= std::chrono::microseconds(max_budget_us)) break;
            PendingTask task{};
            bool has_task = false;
            {
                std::lock_guard<std::mutex> lk(mu_);
                if (queue_.empty()) break;
                task = std::move(queue_.front());
                queue_.pop_front();
                has_task = true;
            }
            if (!has_task) break;

            const uint64_t cur_gen = generation_.load(std::memory_order_acquire);
            if (task.bind_generation && task.generation != cur_gen) {
                {
                    std::lock_guard<std::mutex> lk(mu_);
                    ++total_invalidated_;
                }
                if (task.cancel) task.cancel(EngineTaskStatus::Invalidated);
                continue;
            }

            const auto now = std::chrono::steady_clock::now();
            if (now >= task.deadline || (task.start && !task.start->claim())) {
                {
                    std::lock_guard<std::mutex> lk(mu_);
                    ++total_expired_;
                }
                if (task.cancel) task.cancel(EngineTaskStatus::TimedOut);
                continue;
            }

            core::CallbackOwner::Lease lease(task.owner);
            if (task.owner && !lease) {
                task.cancel(EngineTaskStatus::Invalidated);
                std::lock_guard lock(mu_);
                ++total_invalidated_;
                continue;
            }
            try {
                task.run();
            } catch (...) {
                task.cancel(EngineTaskStatus::Failed);
            }
            {
                std::lock_guard<std::mutex> lk(mu_);
                ++total_executed_;
            }
            ++executed;
        }
        return executed;
    }

private:
    struct PendingTask {
        std::shared_ptr<core::CallbackOwner>   owner;
        std::shared_ptr<TaskStart>             start;
        uint64_t                              generation = 0;
        bool                                  bind_generation = true;
        std::chrono::steady_clock::time_point deadline{};
        std::function<void()>                 run;
        std::function<void(EngineTaskStatus)> cancel;
    };

    const size_t                      max_pending_;
    mutable std::mutex                mu_;
    std::deque<PendingTask>           queue_;
    std::atomic<uint64_t>             generation_{1};
    std::atomic<const void*>          consumer_owner_{nullptr};
    std::atomic<bool>                 draining_{false};
    bool                              closed_ = false;
    uint64_t                          total_enqueued_ = 0;
    uint64_t                          total_executed_ = 0;
    uint64_t                          total_expired_ = 0;
    uint64_t                          total_invalidated_ = 0;
    uint64_t                          total_rejected_ = 0;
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
    bool register_mod_method(const std::string& mod_id, const std::string& method_name, MethodHandler handler);
    bool unregister_mod_method(const std::string& mod_id, const std::string& method_name);
    size_t unregister_all_mod_methods(const std::string& mod_id);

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
    void* stop_event_ = nullptr;   // Win32 HANDLE
    void* initial_pipe_ = nullptr; // Win32 HANDLE created synchronously in start()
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
