#pragma once

#include <condition_variable>
#include <memory>
#include <mutex>
#include <string>
#include <utility>

namespace fc::core {

// One admission gate per DLL load, never reused across reloads at the same address.
class CallbackOwner {
public:
    explicit CallbackOwner(std::string mod_id = {}) : id(std::move(mod_id)) {}
    const std::string id;
    class Lease {
    public:
        explicit Lease(std::shared_ptr<CallbackOwner> owner) : owner_(std::move(owner)) {
            if (!owner_) return;
            std::lock_guard lock(owner_->mu_);
            if (owner_->closing_) return;
            ++owner_->active_;
            entered_ = true;
        }
        Lease(const Lease&) = delete;
        Lease& operator=(const Lease&) = delete;
        explicit operator bool() const { return entered_; }
        ~Lease() {
            if (!entered_) return;
            std::lock_guard lock(owner_->mu_);
            if (--owner_->active_ == 0 && owner_->closing_) owner_->idle_.notify_all();
        }
    private:
        std::shared_ptr<CallbackOwner> owner_;
        bool entered_ = false;
    };

    void close() {
        std::lock_guard lock(mu_);
        closing_ = true;
    }
    void wait_idle() {
        std::unique_lock lock(mu_);
        idle_.wait(lock, [this] { return !active_; });
    }
private:
    std::mutex mu_;
    std::condition_variable idle_;
    size_t active_ = 0;
    bool closing_ = false;
};

} // namespace fc::core
