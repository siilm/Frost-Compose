#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace fc::hook {

struct HookSpec {
    std::string          name;
    uintptr_t            target_address = 0;
    size_t               required_alignment = 1;
    std::vector<uint8_t> expected_bytes; // Optional EXPECT prologue check
};

struct CallbackEntry {
    uint64_t                    id = 0;
    int                         priority = 0; // Lower runs earlier
    std::function<void(void*)>  fn;
};

/*
 * Central HookHub (Level 2 Section 2.2):
 * - Single owner per target address.
 * - Validates address, alignment, and EXPECT prologue bytes.
 * - Priority-ordered callback chain.
 * - Tracks in-flight invocations and drains before detaching in reverse installation order.
 */
class HookHub {
public:
    HookHub() = default;
    ~HookHub();

    HookHub(const HookHub&) = delete;
    HookHub& operator=(const HookHub&) = delete;

    /* Installs/registers a managed hook target after EXPECT & address validation. */
    bool register_target(const HookSpec& spec, std::function<void()> on_uninstall = nullptr);

    /* Adds a priority-ordered callback to an installed target (returns callback id, 0 on failure). */
    uint64_t add_callback(uintptr_t target_address, int priority, std::function<void(void*)> fn);

    /* Dispatches all callbacks for target_address in priority order while tracking in-flight calls. */
    bool dispatch(uintptr_t target_address, void* context);

    /* Uninstalls a single target after draining in-flight calls. */
    bool uninstall_target(uintptr_t target_address);

    /* Uninstalls all targets in strict reverse installation order, draining in-flight calls. */
    void shutdown();

    size_t active_target_count() const;

private:
    struct ManagedTarget {
        HookSpec                   spec;
        std::vector<CallbackEntry> callbacks;
        std::function<void()>      on_uninstall;
        std::atomic<bool>          active{true};
        std::atomic<uint32_t>      in_flight{0};
    };

    static void drain_target(ManagedTarget& target);

    mutable std::mutex                          mu_;
    std::vector<std::shared_ptr<ManagedTarget>> install_order_;
    uint64_t                                    next_callback_id_ = 1;
};

} // namespace fc::hook
