#pragma once

#include "bf1/world/world_service.hpp"
#include "core/callback_owner.hpp"
#include "core/inline_hook.hpp"
#include "core/ipc_server.hpp"
#include "core/pe_info.hpp"
#include "sdk/fc_sdk.h"

#include <windows.h>

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace fc::bf1::tick {

// Engine logic tick callback invoked on the engine main loop thread (GameLoop).
// Callbacks run before queued operations. A level or world replacement starts a new generation.
using EngineTickCallback = void (*)(float dt_sec, bool level_changed, void* user_data);

struct EngineTickStatus {
    bool                       active = false;
    bool                       hooked = false;
    bool                       synthetic = false;
    std::string                tick_source = "none";
    uintptr_t                  target_rva = 0;
    uint64_t                   tick_count = 0;
    uint32_t                   thread_id = 0;
    float                      last_dt_ms = 0.0f;
    uint64_t                   level_transitions = 0;
    fc::ipc::EngineQueueStats  queue_stats{};
};

/*
 * BF1 Engine Logic Tick Pump (Phase 1B):
 * - Hooks the non-render Frostbite GameLoop step (bf1_no_drm.exe 5161504 RVA 0x2F4680)
 *   via InlineHookManager with EXPECT prologue verification and reversible uninstall.
 * - Acts as the sole consumer of EngineCommandQueue with bounded per-tick task & time budgets.
 * - Advances EngineCommandQueue generation on ClientLevel transitions so stale level tasks
 *   never touch destroyed objects.
 * - Runs completely independently of GameRenderer / CameraController (RenderReady is optional).
 * - Also supports init_synthetic() + pump_synthetic_tick() for deterministic unit testing
 *   without a live BF1 process or renderer.
 */
class EngineTickPump {
public:
    static constexpr size_t   kDefaultMaxTasksPerTick = 16;
    static constexpr uint64_t kDefaultDrainBudgetUs = 4000;

    EngineTickPump() = default;
    ~EngineTickPump();

    EngineTickPump(const EngineTickPump&) = delete;
    EngineTickPump& operator=(const EngineTickPump&) = delete;

    bool init(const fc::pe::ModuleFingerprint& mod,
              fc::core::InlineHookManager* inline_hooks,
              const fc::bf1::world::WorldService* world,
              fc::ipc::EngineCommandQueue* engine_queue);

    // Deterministic synthetic pump for unit/fixture tests without a live BF1 host or camera.
    bool init_synthetic(fc::ipc::EngineCommandQueue* engine_queue,
                        const fc::bf1::world::WorldService* world = nullptr,
                        std::string source_label = "synthetic_pump");

    // Drives one synthetic tick (valid only when initialized via init_synthetic).
    bool pump_synthetic_tick(float dt_sec = 0.016f, uintptr_t synthetic_level_va = 0);

    // Closes pending tasks, unhooks GameLoop::tick, drains in-flight calls, and releases queue consumer.
    void shutdown();

    // Requests Frostbite's GameLoop to return false on the next tick for clean headless shutdown.
    void request_host_exit() noexcept { host_exit_requested_.store(true, std::memory_order_release); }
    bool host_exit_requested() const noexcept { return host_exit_requested_.load(std::memory_order_acquire); }

    bool is_active() const noexcept { return active_.load(std::memory_order_acquire); }
    bool on_tick_thread() const noexcept {
        return last_tick_tid_.load(std::memory_order_acquire) == GetCurrentThreadId();
    }
    bool is_hooked() const noexcept { return hooked_.load(std::memory_order_acquire); }
    uint64_t tick_count() const noexcept { return tick_count_.load(std::memory_order_acquire); }

    void set_drain_budget(size_t max_tasks, uint64_t max_budget_us) noexcept {
        max_tasks_per_tick_.store(max_tasks == 0 ? 1 : max_tasks, std::memory_order_release);
        drain_budget_us_.store(max_budget_us, std::memory_order_release);
    }

    uint64_t register_tick_callback(EngineTickCallback fn, void* user_data,
                                    std::shared_ptr<core::CallbackOwner> owner = {});
    uint64_t register_abi_tick_callback(FcTickCallback fn, void* user_data,
                                        std::shared_ptr<core::CallbackOwner> owner = {});
    bool unregister_tick_callback(uint64_t callback_id);
    void remove_owner(const std::shared_ptr<core::CallbackOwner>& owner);

    EngineTickStatus get_status() const;

private:
    struct CallbackSlot {
        uint64_t                             id = 0;
        EngineTickCallback                   fn = nullptr;
        FcTickCallback                       abi_fn = nullptr;
        void*                                user_data = nullptr;
        std::shared_ptr<core::CallbackOwner> owner;
        std::atomic<bool>                    active{true};
        std::atomic<uint32_t>                in_flight{0};
    };

    static uint8_t __fastcall hooked_gameloop_tick(void* game_loop_ctx);
    void dispatch_tick(float dt_sec, bool has_explicit_level, uintptr_t explicit_level_va);

    static std::atomic<EngineTickPump*> s_active_;

    fc::core::InlineHookManager*        inline_hooks_ = nullptr;
    const fc::bf1::world::WorldService* world_ = nullptr;
    fc::ipc::EngineCommandQueue*        engine_queue_ = nullptr;

    uint64_t                            hook_id_ = 0;
    void*                               orig_tick_fn_ = nullptr;
    uintptr_t                           target_rva_ = 0;
    std::string                         tick_source_ = "none";

    std::atomic<bool>                   active_{false};
    std::atomic<bool>                   hooked_{false};
    std::atomic<bool>                   synthetic_{false};
    std::atomic<bool>                   accepting_ticks_{false};
    std::atomic<bool>                   host_exit_requested_{false};
    std::atomic<uint32_t>               in_flight_{0};
    std::atomic<uint32_t>               dispatch_tid_{0};
    std::atomic<uint32_t>               last_tick_tid_{0};
    std::atomic<uint64_t>               tick_count_{0};
    std::atomic<uint64_t>               level_transitions_{0};
    std::atomic<size_t>                 max_tasks_per_tick_{kDefaultMaxTasksPerTick};
    std::atomic<uint64_t>               drain_budget_us_{kDefaultDrainBudgetUs};

    mutable std::mutex                  mu_;
    uint64_t                            next_cb_id_ = 1;
    std::vector<std::shared_ptr<CallbackSlot>> callbacks_;
    uintptr_t                           last_level_va_ = 0;
    uintptr_t                           last_world_va_ = 0;
    bool                                sampled_scene_ = false;
    uint64_t                            last_tick_qpc_ = 0;
    int64_t                             qpc_freq_ = 0;
    float                               last_dt_ms_ = 0.0f;
};

} // namespace fc::bf1::tick
