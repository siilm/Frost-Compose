#include "core/hook_hub.hpp"
#include "core/log.hpp"
#include "core/memory.hpp"

#include <windows.h>

#include <algorithm>
#include <cstdio>

namespace fc::hook {

namespace {

std::string hex_addr(uintptr_t addr) {
    char buf[32]{};
    std::snprintf(buf, sizeof(buf), "0x%llX", static_cast<unsigned long long>(addr));
    return std::string(buf);
}

} // namespace

HookHub::~HookHub() {
    shutdown();
}

bool HookHub::register_target(const HookSpec& spec, std::function<void()> on_uninstall) {
    if (!fc::mem::is_canonical_user_ptr(spec.target_address)) {
        fc::log::error("hook_hub", "rejected non-canonical hook target", {
            {"name", spec.name},
            {"target", hex_addr(spec.target_address)}
        });
        return false;
    }

    if (spec.required_alignment > 1 && (spec.target_address % spec.required_alignment) != 0) {
        fc::log::error("hook_hub", "rejected misaligned hook target", {
            {"name", spec.name},
            {"target", hex_addr(spec.target_address)},
            {"align", std::to_string(spec.required_alignment)}
        });
        return false;
    }

    if (!spec.expected_bytes.empty()) {
        std::vector<uint8_t> actual(spec.expected_bytes.size());
        if (!fc::mem::safe_read_bytes(spec.target_address, actual.data(), actual.size())) {
            fc::log::error("hook_hub", "failed to read prologue for EXPECT validation", {
                {"name", spec.name},
                {"target", hex_addr(spec.target_address)}
            });
            return false;
        }
        if (actual != spec.expected_bytes) {
            fc::log::error("hook_hub", "EXPECT prologue byte check failed (fail-closed)", {
                {"name", spec.name},
                {"target", hex_addr(spec.target_address)}
            });
            return false;
        }
    }

    std::lock_guard<std::mutex> lk(mu_);
    for (const auto& t : install_order_) {
        if (t->spec.target_address == spec.target_address) {
            fc::log::warn("hook_hub", "target already registered; reusing existing hub entry", {
                {"name", spec.name},
                {"target", hex_addr(spec.target_address)}
            });
            return true;
        }
    }

    auto entry = std::make_shared<ManagedTarget>();
    entry->spec = spec;
    entry->on_uninstall = std::move(on_uninstall);
    install_order_.push_back(std::move(entry));

    fc::log::info("hook_hub", "registered hook target", {
        {"name", spec.name},
        {"target", hex_addr(spec.target_address)}
    });
    return true;
}

uint64_t HookHub::add_callback(uintptr_t target_address, int priority, std::function<void(void*)> fn) {
    if (!fn) return 0;

    std::lock_guard<std::mutex> lk(mu_);
    for (auto& t : install_order_) {
        if (t->spec.target_address == target_address && t->active.load(std::memory_order_acquire)) {
            const uint64_t id = next_callback_id_++;
            t->callbacks.push_back(CallbackEntry{id, priority, std::move(fn)});
            std::stable_sort(t->callbacks.begin(), t->callbacks.end(),
                             [](const CallbackEntry& a, const CallbackEntry& b) {
                                 return a.priority < b.priority;
                             });
            return id;
        }
    }
    return 0;
}

bool HookHub::dispatch(uintptr_t target_address, void* context) {
    std::shared_ptr<ManagedTarget> target;
    std::vector<CallbackEntry> snapshot;

    {
        std::lock_guard<std::mutex> lk(mu_);
        for (const auto& t : install_order_) {
            if (t->spec.target_address == target_address && t->active.load(std::memory_order_acquire)) {
                target = t;
                target->in_flight.fetch_add(1, std::memory_order_acq_rel);
                snapshot = t->callbacks;
                break;
            }
        }
    }

    if (!target) {
        return false;
    }

    for (const auto& cb : snapshot) {
        if (cb.fn) {
            cb.fn(context);
        }
    }

    target->in_flight.fetch_sub(1, std::memory_order_acq_rel);
    return true;
}

void HookHub::drain_target(ManagedTarget& target) {
    target.active.store(false, std::memory_order_release);
    while (target.in_flight.load(std::memory_order_acquire) != 0) {
        Sleep(1);
    }
}

bool HookHub::uninstall_target(uintptr_t target_address) {
    std::shared_ptr<ManagedTarget> target;
    {
        std::lock_guard<std::mutex> lk(mu_);
        for (auto it = install_order_.begin(); it != install_order_.end(); ++it) {
            if ((*it)->spec.target_address == target_address) {
                target = *it;
                install_order_.erase(it);
                break;
            }
        }
    }

    if (!target) return false;
    drain_target(*target);
    if (target->on_uninstall) {
        target->on_uninstall();
    }
    fc::log::info("hook_hub", "uninstalled hook target", {
        {"name", target->spec.name},
        {"target", hex_addr(target->spec.target_address)}
    });
    return true;
}

void HookHub::shutdown() {
    std::vector<std::shared_ptr<ManagedTarget>> to_remove;
    {
        std::lock_guard<std::mutex> lk(mu_);
        to_remove.swap(install_order_);
    }

    // Reverse installation order
    for (auto it = to_remove.rbegin(); it != to_remove.rend(); ++it) {
        auto& target = *it;
        drain_target(*target);
        if (target->on_uninstall) {
            target->on_uninstall();
        }
        fc::log::info("hook_hub", "detached hook target during shutdown", {
            {"name", target->spec.name},
            {"target", hex_addr(target->spec.target_address)}
        });
    }
}

size_t HookHub::active_target_count() const {
    std::lock_guard<std::mutex> lk(mu_);
    return install_order_.size();
}

} // namespace fc::hook
