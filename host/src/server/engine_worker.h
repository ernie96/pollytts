// One emulated engine process running on its own host thread. Requests are written to its stdin
// channel; its stdout arrives in a byte queue the pipe server reads from.
#pragma once

#include <atomic>
#include <condition_variable>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

#include "emu/process.h"

namespace pollyhost {

class EngineWorker {
public:
    EngineWorker(std::string name, pemu::ProcessConfig cfg,
                 std::function<void(pemu::Process&)> before_run = nullptr);
    ~EngineWorker();
    EngineWorker(const EngineWorker&) = delete;
    EngineWorker& operator=(const EngineWorker&) = delete;

    // Loads the program, starts it and waits for its READY line.
    bool start(std::string& error);
    // False once the program has exited or mark_broken() was called.
    bool alive() const;
    const std::string& name() const { return name_; }
    // The reply stream is out of step (e.g. a drain timed out); the host replaces this engine.
    void mark_broken();

    // One request uses the engine at a time. Unlike a mutex, a claim may be released from another
    // thread: after a STOP the host answers the client at once and a background thread reads the
    // rest of the engine's reply before releasing it.
    bool try_claim();
    void claim();
    void release();

    void send(const void* data, size_t n);
    void send(const std::string& s) { send(s.data(), s.size()); }
    // Blocking reads of the engine's stdout. false on timeout or when the engine has exited.
    bool read_line(std::string& out, int timeout_ms);
    bool read_exact(void* dst, size_t n, int timeout_ms);

private:
    void on_stdout(const void* data, size_t n);
    bool wait_bytes(size_t n, int timeout_ms, std::unique_lock<std::mutex>& lock);

    std::string name_;
    pemu::ProcessConfig cfg_;
    std::function<void(pemu::Process&)> before_run_;
    std::shared_ptr<pemu::InputChannel> input_;
    std::unique_ptr<pemu::Process> proc_;
    std::thread thread_;

    mutable std::mutex out_mu_;
    std::condition_variable out_cv_;
    std::deque<uint8_t> out_;
    bool exited_ = false;
    int exit_status_ = 0;

    std::atomic<bool> busy_{false};
    std::atomic<bool> broken_{false};
    std::string err_line_;  // partial stderr line from the engine (engine thread only)
};

// One request's exclusive use of an engine (see EngineWorker::try_claim). Releases the claim when
// destroyed, from whichever thread holds it last.
class EngineLease {
public:
    EngineLease() = default;
    // Takes over a claim the caller already holds.
    explicit EngineLease(std::shared_ptr<EngineWorker> w) : worker_(std::move(w)) {}
    EngineLease(EngineLease&& o) noexcept : worker_(std::move(o.worker_)) {}
    EngineLease& operator=(EngineLease&& o) noexcept {
        if (this != &o) {
            reset();
            worker_ = std::move(o.worker_);
        }
        return *this;
    }
    EngineLease(const EngineLease&) = delete;
    EngineLease& operator=(const EngineLease&) = delete;
    ~EngineLease() { reset(); }

    EngineWorker* get() const { return worker_.get(); }
    EngineWorker* operator->() const { return worker_.get(); }
    explicit operator bool() const { return worker_ != nullptr; }
    void reset() {
        if (worker_) worker_->release();
        worker_.reset();
    }

private:
    std::shared_ptr<EngineWorker> worker_;
};

// After a STOP was sent and the client already answered: a background thread reads and discards
// the rest of the engine's SPEAK reply (frames, END), then releases the engine. If the reply does
// not end within timeout_ms the engine is marked broken so it gets replaced.
void drain_reply_in_background(EngineLease lease, int timeout_ms);

}  // namespace pollyhost
