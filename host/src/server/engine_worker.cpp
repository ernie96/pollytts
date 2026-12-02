#include "engine_worker.h"

#include <chrono>
#include <thread>
#include <vector>
#include <cstdio>

#ifdef __APPLE__
#include <pthread.h>
#endif

namespace pollyhost {

namespace {
constexpr int kReadyTimeoutMs = 60000;

#ifdef __APPLE__
// Secondary threads get 512 KB of stack on iOS and macOS. Translated guest code (PEMU_CPU=aot)
// nests one host call per guest call, so the engine runs on a thread with a larger stack. Only
// the pages actually touched count as memory.
constexpr size_t kEngineStackBytes = size_t(16) << 20;

int run_process(pemu::Process& proc) {
    struct Job {
        pemu::Process* proc;
        int status;
    } job{&proc, 128};
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, kEngineStackBytes);
    pthread_t t;
    auto body = [](void* arg) -> void* {
        auto* j = static_cast<Job*>(arg);
        j->status = j->proc->run();
        return nullptr;
    };
    const int rc = pthread_create(&t, &attr, body, &job);
    pthread_attr_destroy(&attr);
    if (rc != 0) return proc.run();  // fall back to the calling thread's stack
    pthread_join(t, nullptr);
    return job.status;
}
#else
int run_process(pemu::Process& proc) { return proc.run(); }
#endif
}  // namespace

EngineWorker::EngineWorker(std::string name, pemu::ProcessConfig cfg,
                           std::function<void(pemu::Process&)> before_run)
    : name_(std::move(name)), cfg_(std::move(cfg)), before_run_(std::move(before_run)),
      input_(std::make_shared<pemu::InputChannel>()) {}

EngineWorker::~EngineWorker() {
    if (proc_) {
        input_->push("QUIT\n", 5);
        input_->close();
        proc_->request_kill();
    }
    if (thread_.joinable()) thread_.join();
}

bool EngineWorker::start(std::string& error) {
    cfg_.stdin_channel = input_;
    cfg_.on_stdout = [this](const void* d, size_t n) { on_stdout(d, n); };
    cfg_.on_stderr = [this](const void* d, size_t n) {
        // Engines write their messages in pieces; log whole lines with the engine name in front.
        err_line_.append(static_cast<const char*>(d), n);
        size_t nl;
        while ((nl = err_line_.find('\n')) != std::string::npos) {
            std::fprintf(stderr, "[%s] %s\n", name_.c_str(), err_line_.substr(0, nl).c_str());
            err_line_.erase(0, nl + 1);
        }
    };
    proc_ = std::make_unique<pemu::Process>(cfg_);
    if (!proc_->load(error)) {
        error = name_ + ": " + error;
        return false;
    }
    if (before_run_) before_run_(*proc_);
    thread_ = std::thread([this] {
        int status = run_process(*proc_);
        std::lock_guard lock(out_mu_);
        exited_ = true;
        exit_status_ = status;
        out_cv_.notify_all();
    });
    std::string ready;
    if (!read_line(ready, kReadyTimeoutMs) || ready != "READY") {
        error = name_ + " did not start (" + (ready.empty() ? "no reply" : ready) + ")";
        return false;
    }
    return true;
}

bool EngineWorker::alive() const {
    std::lock_guard lock(out_mu_);
    return proc_ && !exited_ && !broken_;
}

void EngineWorker::mark_broken() { broken_ = true; }

bool EngineWorker::try_claim() {
    bool expected = false;
    return busy_.compare_exchange_strong(expected, true);
}

void EngineWorker::claim() {
    while (!try_claim()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
}

void EngineWorker::release() { busy_ = false; }

void EngineWorker::send(const void* data, size_t n) { input_->push(data, n); }

void EngineWorker::on_stdout(const void* data, size_t n) {
    const auto* p = static_cast<const uint8_t*>(data);
    {
        std::lock_guard lock(out_mu_);
        out_.insert(out_.end(), p, p + n);
    }
    out_cv_.notify_all();
}

bool EngineWorker::wait_bytes(size_t n, int timeout_ms, std::unique_lock<std::mutex>& lock) {
    return out_cv_.wait_for(lock, std::chrono::milliseconds(timeout_ms),
                            [&] { return out_.size() >= n || exited_; }) &&
           out_.size() >= n;
}

bool EngineWorker::read_line(std::string& out, int timeout_ms) {
    out.clear();
    std::unique_lock lock(out_mu_);
    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    for (;;) {
        for (size_t i = 0; i < out_.size(); ++i) {
            if (out_[i] == '\n') {
                out.assign(out_.begin(), out_.begin() + static_cast<ptrdiff_t>(i));
                out_.erase(out_.begin(), out_.begin() + static_cast<ptrdiff_t>(i + 1));
                if (!out.empty() && out.back() == '\r') out.pop_back();
                return true;
            }
        }
        if (exited_) return false;
        if (out_cv_.wait_until(lock, deadline) == std::cv_status::timeout) return false;
    }
}

bool EngineWorker::read_exact(void* dst, size_t n, int timeout_ms) {
    std::unique_lock lock(out_mu_);
    if (!wait_bytes(n, timeout_ms, lock)) return false;
    auto* d = static_cast<uint8_t*>(dst);
    std::copy(out_.begin(), out_.begin() + static_cast<ptrdiff_t>(n), d);
    out_.erase(out_.begin(), out_.begin() + static_cast<ptrdiff_t>(n));
    return true;
}

void drain_reply_in_background(EngineLease lease, int timeout_ms) {
    std::thread([lease = std::move(lease), timeout_ms]() mutable {
        EngineWorker& eng = *lease.get();
        constexpr uint32_t kMaxFrameBytes = 16u << 20;
        std::vector<uint8_t> buf;
        for (;;) {
            uint8_t hdr[4];
            if (!eng.read_exact(hdr, 4, timeout_ms)) {
                eng.mark_broken();
                return;
            }
            uint32_t n = uint32_t(hdr[0]) | (uint32_t(hdr[1]) << 8) | (uint32_t(hdr[2]) << 16) | (uint32_t(hdr[3]) << 24);
            if (n == 0) break;
            buf.resize(n);
            if (n > kMaxFrameBytes || !eng.read_exact(buf.data(), n, timeout_ms)) {
                eng.mark_broken();
                return;
            }
        }
        std::string line;
        if (!eng.read_line(line, timeout_ms)) eng.mark_broken();
    }).detach();
}

}  // namespace pollyhost
