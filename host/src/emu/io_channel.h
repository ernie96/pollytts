// Byte queue standing in for the guest's stdin. A host thread (or the pipe server) pushes bytes;
// the emulator reads them without ever blocking inside Unicorn.
#pragma once

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <mutex>

namespace pemu {

class InputChannel {
public:
    using Clock = std::chrono::steady_clock;

    void push(const void* data, size_t n) {
        {
            std::lock_guard lock(mu_);
            const auto* p = static_cast<const uint8_t*>(data);
            bytes_.insert(bytes_.end(), p, p + n);
        }
        cv_.notify_all();
    }

    void close() {
        {
            std::lock_guard lock(mu_);
            closed_ = true;
        }
        cv_.notify_all();
    }

    // Copies up to n bytes; never blocks. Returns 0 when empty (check closed() for EOF).
    size_t try_read(void* dst, size_t n) {
        std::lock_guard lock(mu_);
        size_t take = n < bytes_.size() ? n : bytes_.size();
        auto* out = static_cast<uint8_t*>(dst);
        for (size_t i = 0; i < take; ++i) out[i] = bytes_[i];
        bytes_.erase(bytes_.begin(), bytes_.begin() + static_cast<ptrdiff_t>(take));
        return take;
    }

    bool readable() {
        std::lock_guard lock(mu_);
        return !bytes_.empty() || closed_;
    }

    bool closed() {
        std::lock_guard lock(mu_);
        return closed_ && bytes_.empty();
    }

    // Waits until data arrives, the channel closes, or the deadline passes.
    void wait_until(Clock::time_point deadline) {
        std::unique_lock lock(mu_);
        cv_.wait_until(lock, deadline, [&] { return !bytes_.empty() || closed_ || woken_; });
        woken_ = false;
    }

    // Wakes a waiter without data (used to stop the emulator from another thread).
    void wake() {
        {
            std::lock_guard lock(mu_);
            woken_ = true;
        }
        cv_.notify_all();
    }

private:
    std::mutex mu_;
    std::condition_variable cv_;
    std::deque<uint8_t> bytes_;
    bool closed_ = false;
    bool woken_ = false;
};

}  // namespace pemu
