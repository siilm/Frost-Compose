#include "bf1/tick/engine_tick_pump.hpp"

#include "core/log.hpp"
#include "core/pattern_scanner.hpp"

#include <algorithm>
#include <cstdio>

namespace fc::bf1::tick {

std::atomic<EngineTickPump*> EngineTickPump::s_active_{nullptr};

namespace {

// Verified unique AOB on bf1_no_drm.exe (build 5161504, TimeDateStamp=0x6B04315C,
// SHA256=9191665B7E8221E9FFD759A5474AB75F68D5E421C8AD3F7A03B574E92CEE3373):
// RVA 0x2F4680 (GameLoop single-step tick on dedicated "GameLoop" engine thread):
//   +00: 40 53                   push rbx
//   +02: 48 83 EC 20             sub  rsp, 0x20
//   +06: 48 8B D9                mov  rbx, rcx
//   +09: F0 FF 05 ?? ?? ?? ??    lock inc dword ptr [g_HeartbeatCounter]
//   +16: 48 8B 49 08             mov  rcx, [rcx+0x08]  ; fb::Main*
//   +20: 48 8B 01                mov  rax, [rcx]
//   +23: FF 90 B8 00 00 00       call qword ptr [rax+0xB8] ; Main::update()
//   +29: 84 C0                   test al, al
//   +31: 74 ??                   je   exit_false
constexpr const char* kGameLoopTickAob =
    "40 53 48 83 EC 20 48 8B D9 F0 FF 05 ? ? ? ? 48 8B 49 08 48 8B 01 FF 90 B8 00 00 00 84 C0 74";

constexpr uint8_t kGameLoopTickPrologue[9] = {
    0x40, 0x53, 0x48, 0x83, 0xEC, 0x20, 0x48, 0x8B, 0xD9
};

constexpr const char* kTickHookOwner = "__fc_engine_tick__";

std::string hex_va(uintptr_t v) {
    char buf[32]{};
    std::snprintf(buf, sizeof(buf), "0x%llX", static_cast<unsigned long long>(v));
    return std::string(buf);
}

int64_t query_qpc() noexcept {
    LARGE_INTEGER li{};
    QueryPerformanceCounter(&li);
    return li.QuadPart;
}

int64_t query_qpc_freq() noexcept {
    LARGE_INTEGER li{};
    QueryPerformanceFrequency(&li);
    return li.QuadPart > 0 ? li.QuadPart : 1;
}

} // namespace

EngineTickPump::~EngineTickPump() {
    shutdown();
}

bool EngineTickPump::init(const fc::pe::ModuleFingerprint& mod,
                          fc::core::InlineHookManager* inline_hooks,
                          const fc::bf1::world::WorldService* world,
                          fc::ipc::EngineCommandQueue* engine_queue) {
    shutdown();
    if (mod.image_base == 0 || mod.size_of_image == 0 || !inline_hooks || !engine_queue) {
        return false;
    }

    const auto scan = fc::scan::scan_module_unique(mod, "GameLoop_Tick", kGameLoopTickAob);
    if (!scan.ok) {
        fc::log::warn("tick", "GameLoop_Tick AOB did not uniquely match", {
            {"match_count", std::to_string(scan.match_count)}
        });
        return false;
    }

    engine_queue->reset_open();
    if (!engine_queue->acquire_consumer(this)) {
        fc::log::error("tick", "EngineCommandQueue already has an active consumer");
        return false;
    }

    inline_hooks_ = inline_hooks;
    world_ = world;
    engine_queue_ = engine_queue;
    target_rva_ = scan.address - mod.image_base;
    tick_source_ = "gameloop_main";
    qpc_freq_ = query_qpc_freq();
    last_tick_qpc_ = static_cast<uint64_t>(query_qpc());
    last_level_va_ = last_world_va_ = 0;
    sampled_scene_ = false;
    last_dt_ms_ = 0.0f;
    tick_count_.store(0, std::memory_order_release);
    level_transitions_.store(0, std::memory_order_release);
    last_tick_tid_.store(0, std::memory_order_release);
    host_exit_requested_.store(false, std::memory_order_release);

    EngineTickPump* expected = nullptr;
    if (!s_active_.compare_exchange_strong(expected, this, std::memory_order_acq_rel)) {
        engine_queue_->release_consumer(this);
        engine_queue_ = nullptr;
        inline_hooks_ = nullptr;
        world_ = nullptr;
        fc::log::error("tick", "another EngineTickPump instance is already active");
        return false;
    }

    accepting_ticks_.store(true, std::memory_order_release);
    std::string err;
    uint64_t hid = 0;
    if (!inline_hooks_->install(
            kTickHookOwner,
            scan.address,
            reinterpret_cast<void*>(&EngineTickPump::hooked_gameloop_tick),
            &orig_tick_fn_,
            kGameLoopTickPrologue,
            sizeof(kGameLoopTickPrologue),
            0,
            hid,
            err)) {
        accepting_ticks_.store(false, std::memory_order_release);
        s_active_.store(nullptr, std::memory_order_release);
        engine_queue_->release_consumer(this);
        engine_queue_ = nullptr;
        inline_hooks_ = nullptr;
        world_ = nullptr;
        fc::log::error("tick", "failed to install GameLoop_Tick inline hook", {
            {"target_rva", hex_va(target_rva_)},
            {"error", err}
        });
        return false;
    }

    hook_id_ = hid;
    hooked_.store(true, std::memory_order_release);
    synthetic_.store(false, std::memory_order_release);
    active_.store(true, std::memory_order_release);

    fc::log::info("tick", "EngineTickPump initialized on GameLoop thread", {
        {"tick_source", tick_source_},
        {"target_rva", hex_va(target_rva_)},
        {"hook_id", std::to_string(hook_id_)}
    });
    return true;
}

bool EngineTickPump::init_synthetic(fc::ipc::EngineCommandQueue* engine_queue,
                                    const fc::bf1::world::WorldService* world,
                                    std::string source_label) {
    shutdown();
    if (!engine_queue) return false;

    engine_queue->reset_open();
    if (!engine_queue->acquire_consumer(this)) {
        return false;
    }

    engine_queue_ = engine_queue;
    world_ = world;
    inline_hooks_ = nullptr;
    hook_id_ = 0;
    orig_tick_fn_ = nullptr;
    target_rva_ = 0;
    tick_source_ = source_label.empty() ? std::string("synthetic_pump") : std::move(source_label);
    qpc_freq_ = query_qpc_freq();
    last_tick_qpc_ = static_cast<uint64_t>(query_qpc());
    last_level_va_ = last_world_va_ = 0;
    sampled_scene_ = false;
    last_dt_ms_ = 0.0f;
    tick_count_.store(0, std::memory_order_release);
    level_transitions_.store(0, std::memory_order_release);
    last_tick_tid_.store(0, std::memory_order_release);
    host_exit_requested_.store(false, std::memory_order_release);

    accepting_ticks_.store(true, std::memory_order_release);
    hooked_.store(false, std::memory_order_release);
    synthetic_.store(true, std::memory_order_release);
    active_.store(true, std::memory_order_release);
    return true;
}

bool EngineTickPump::pump_synthetic_tick(float dt_sec, uintptr_t synthetic_level_va) {
    if (!synthetic_.load(std::memory_order_acquire) || !accepting_ticks_.load(std::memory_order_acquire)) {
        return false;
    }
    in_flight_.fetch_add(1, std::memory_order_acq_rel);
    struct FlightGuard {
        std::atomic<uint32_t>& counter;
        ~FlightGuard() { counter.fetch_sub(1, std::memory_order_acq_rel); }
    } guard{in_flight_};

    const float clamped_dt = std::clamp(dt_sec, 0.0001f, 0.25f);
    dispatch_tick(clamped_dt, true, synthetic_level_va);
    return true;
}

void EngineTickPump::shutdown() {
    const bool was_active = active_.exchange(false, std::memory_order_acq_rel);
    const bool was_hooked = hooked_.exchange(false, std::memory_order_acq_rel);
    const bool was_synth = synthetic_.exchange(false, std::memory_order_acq_rel);
    accepting_ticks_.store(false, std::memory_order_release);

    if (!was_active && !was_hooked && !was_synth && engine_queue_ == nullptr) {
        return;
    }

    if (was_hooked && inline_hooks_ && hook_id_ != 0) {
        inline_hooks_->uninstall(hook_id_);
        hook_id_ = 0;
    }

    // Drain any in-flight hook invocations before releasing resources or clearing s_active_.
    const DWORD self_tid = GetCurrentThreadId();
    while (in_flight_.load(std::memory_order_acquire) != 0) {
        if (dispatch_tid_.load(std::memory_order_acquire) == self_tid) {
            break;
        }
        Sleep(1);
    }

    EngineTickPump* expected = this;
    s_active_.compare_exchange_strong(expected, nullptr, std::memory_order_acq_rel);

    std::vector<std::shared_ptr<CallbackSlot>> slots;
    {
        std::lock_guard<std::mutex> lk(mu_);
        slots.swap(callbacks_);
    }
    for (auto& slot : slots) {
        slot->active.store(false, std::memory_order_release);
        while (slot->in_flight.load(std::memory_order_acquire) != 0) {
            if (dispatch_tid_.load(std::memory_order_acquire) == self_tid) {
                break;
            }
            Sleep(1);
        }
    }

    if (engine_queue_) {
        const size_t dropped = engine_queue_->close_and_fail_pending();
        engine_queue_->release_consumer(this);
        if (dropped > 0) {
            fc::log::info("tick", "failed pending engine queue tasks on shutdown", {
                {"dropped", std::to_string(dropped)}
            });
        }
        engine_queue_ = nullptr;
    }

    if (was_hooked) {
        fc::log::info("tick", "EngineTickPump shut down and GameLoop_Tick hook restored", {
            {"tick_count", std::to_string(tick_count_.load(std::memory_order_acquire))},
            {"target_rva", hex_va(target_rva_)}
        });
    }

    inline_hooks_ = nullptr;
    world_ = nullptr;
    orig_tick_fn_ = nullptr;
    target_rva_ = 0;
    tick_source_ = "none";
}

uint64_t EngineTickPump::register_tick_callback(EngineTickCallback fn, void* user_data,
                                                std::shared_ptr<core::CallbackOwner> owner) {
    if (!fn) return 0;
    std::lock_guard<std::mutex> lk(mu_);
    auto slot = std::make_shared<CallbackSlot>();
    slot->id = next_cb_id_++;
    slot->fn = fn;
    slot->user_data = user_data;
    slot->owner = std::move(owner);
    const uint64_t id = slot->id;
    callbacks_.push_back(std::move(slot));
    return id;
}

uint64_t EngineTickPump::register_abi_tick_callback(FcTickCallback fn, void* user_data,
                                                    std::shared_ptr<core::CallbackOwner> owner) {
    if (!fn) return 0;
    std::lock_guard<std::mutex> lk(mu_);
    auto slot = std::make_shared<CallbackSlot>();
    slot->id = next_cb_id_++;
    slot->abi_fn = fn;
    slot->user_data = user_data;
    slot->owner = std::move(owner);
    const uint64_t id = slot->id;
    callbacks_.push_back(std::move(slot));
    return id;
}

bool EngineTickPump::unregister_tick_callback(uint64_t callback_id) {
    if (callback_id == 0) return false;
    std::shared_ptr<CallbackSlot> removed;
    {
        std::lock_guard<std::mutex> lk(mu_);
        for (auto it = callbacks_.begin(); it != callbacks_.end(); ++it) {
            if ((*it)->id == callback_id) {
                removed = std::move(*it);
                callbacks_.erase(it);
                break;
            }
        }
    }
    if (!removed) return false;
    removed->active.store(false, std::memory_order_release);
    const DWORD self_tid = GetCurrentThreadId();
    while (removed->in_flight.load(std::memory_order_acquire) != 0) {
        if (dispatch_tid_.load(std::memory_order_acquire) == self_tid) {
            break;
        }
        Sleep(1);
    }
    return true;
}

void EngineTickPump::remove_owner(const std::shared_ptr<core::CallbackOwner>& owner) {
    if (!owner) return;
    std::vector<std::shared_ptr<CallbackSlot>> removed;
    {
        std::lock_guard<std::mutex> lk(mu_);
        for (auto it = callbacks_.begin(); it != callbacks_.end(); ) {
            if ((*it)->owner == owner) {
                removed.push_back(std::move(*it));
                it = callbacks_.erase(it);
            } else {
                ++it;
            }
        }
    }
    const DWORD self_tid = GetCurrentThreadId();
    for (auto& slot : removed) {
        slot->active.store(false, std::memory_order_release);
        while (slot->in_flight.load(std::memory_order_acquire) != 0) {
            if (dispatch_tid_.load(std::memory_order_acquire) == self_tid) {
                break;
            }
            Sleep(1);
        }
    }
}

EngineTickStatus EngineTickPump::get_status() const {
    EngineTickStatus st{};
    st.active = active_.load(std::memory_order_acquire);
    st.hooked = hooked_.load(std::memory_order_acquire);
    st.synthetic = synthetic_.load(std::memory_order_acquire);
    st.tick_count = tick_count_.load(std::memory_order_acquire);
    st.thread_id = last_tick_tid_.load(std::memory_order_acquire);
    st.level_transitions = level_transitions_.load(std::memory_order_acquire);
    if (!st.active) return st;
    {
        std::lock_guard<std::mutex> lk(mu_);
        st.tick_source = tick_source_;
        st.target_rva = target_rva_;
        st.last_dt_ms = last_dt_ms_;
    }
    if (engine_queue_) {
        st.queue_stats = engine_queue_->stats();
    }
    return st;
}

uint8_t __fastcall EngineTickPump::hooked_gameloop_tick(void* game_loop_ctx) {
    EngineTickPump* self = s_active_.load(std::memory_order_acquire);
    if (!self) {
        return 0;
    }

    self->in_flight_.fetch_add(1, std::memory_order_acq_rel);
    struct FlightGuard {
        std::atomic<uint32_t>& counter;
        ~FlightGuard() { counter.fetch_sub(1, std::memory_order_acq_rel); }
    } guard{self->in_flight_};

    using OrigFn = uint8_t(__fastcall*)(void*);
    auto orig = reinterpret_cast<OrigFn>(std::atomic_ref<void*>(self->orig_tick_fn_).load(std::memory_order_acquire));
    const uint8_t keep_running = orig ? orig(game_loop_ctx) : 0;

    if (self->host_exit_requested_.load(std::memory_order_acquire)) {
        return 0;
    }

    if (keep_running != 0 && self->accepting_ticks_.load(std::memory_order_acquire)) {
        const uint64_t now_qpc = static_cast<uint64_t>(query_qpc());
        float dt_sec = 0.016f;
        {
            std::lock_guard<std::mutex> lk(self->mu_);
            if (self->last_tick_qpc_ != 0 && now_qpc > self->last_tick_qpc_ && self->qpc_freq_ > 0) {
                dt_sec = static_cast<float>(
                    static_cast<double>(now_qpc - self->last_tick_qpc_) /
                    static_cast<double>(self->qpc_freq_));
            }
            self->last_tick_qpc_ = now_qpc;
        }
        dt_sec = std::clamp(dt_sec, 0.0001f, 0.25f);
        self->dispatch_tick(dt_sec, false, 0);
    }

    return keep_running;
}

void EngineTickPump::dispatch_tick(float dt_sec, bool has_explicit_level, uintptr_t explicit_level_va) {
    const DWORD tid = GetCurrentThreadId();
    dispatch_tid_.store(tid, std::memory_order_release);
    last_tick_tid_.store(tid, std::memory_order_release);
    struct TidGuard {
        std::atomic<uint32_t>& dtid;
        ~TidGuard() { dtid.store(0, std::memory_order_release); }
    } tid_guard{dispatch_tid_};

    bool level_changed = false;
    uintptr_t cur_level = 0, cur_world = 0;
    if (has_explicit_level) {
        cur_level = explicit_level_va;
    } else if (world_ && world_->is_ready()) {
        cur_level = world_->get_client_level();
        cur_world = world_->get_client_game_world();
    }

    std::vector<std::shared_ptr<CallbackSlot>> cbs;
    {
        std::lock_guard<std::mutex> lk(mu_);
        level_changed = sampled_scene_ && (cur_level != last_level_va_ || cur_world != last_world_va_);
        last_world_va_ = cur_world;
        sampled_scene_ = true;
        last_level_va_ = cur_level;
        last_dt_ms_ = dt_sec * 1000.0f;
        cbs = callbacks_;
    }

    if (level_changed) {
        level_transitions_.fetch_add(1, std::memory_order_acq_rel);
        if (engine_queue_) {
            const uint64_t new_gen = engine_queue_->advance_generation();
            fc::log::info("tick", "level transition detected; invalidated stale engine tasks", {
                {"new_generation", std::to_string(new_gen)}
            });
        }
    }

    for (const auto& slot : cbs) {
        if (!accepting_ticks_.load(std::memory_order_acquire)) break;
        if (!slot->active.load(std::memory_order_acquire)) continue;
        core::CallbackOwner::Lease lease(slot->owner);
        if (slot->owner && !lease) continue;
        slot->in_flight.fetch_add(1, std::memory_order_acq_rel);
        struct SlotGuard {
            std::atomic<uint32_t>& count;
            ~SlotGuard() { count.fetch_sub(1, std::memory_order_acq_rel); }
        } slot_guard{slot->in_flight};
        if (!slot->active.load(std::memory_order_acquire)) continue;
        try {
            if (slot->fn) slot->fn(dt_sec, level_changed, slot->user_data);
            else if (slot->abi_fn) slot->abi_fn(dt_sec, slot->user_data);
        } catch (...) {
            slot->active.store(false, std::memory_order_release);
            fc::log::error("tick", "Disabled throwing tick callback", {
                {"id", std::to_string(slot->id)}, {"owner", slot->owner ? slot->owner->id : "runtime"}
            });
        }
    }

    // Sole consumer drain with bounded task count and time budget.
    if (engine_queue_ && accepting_ticks_.load(std::memory_order_acquire)) {
        engine_queue_->drain(
            max_tasks_per_tick_.load(std::memory_order_acquire),
            drain_budget_us_.load(std::memory_order_acquire),
            this);
    }

    tick_count_.fetch_add(1, std::memory_order_acq_rel);
}

} // namespace fc::bf1::tick
