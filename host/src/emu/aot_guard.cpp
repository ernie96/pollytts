#include "aot_guard.h"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <sys/mman.h>
#include <unistd.h>

#include <mutex>
#endif

namespace pemu {

#ifdef _WIN32

namespace {

struct Range {
    uintptr_t lo;
    uint64_t size;
    GuardedFault* fault;
};

int fault_filter(const EXCEPTION_POINTERS* ep, const Range& r) {
    const EXCEPTION_RECORD* er = ep->ExceptionRecord;
    if (er->ExceptionCode != EXCEPTION_ACCESS_VIOLATION || er->NumberParameters < 2) return EXCEPTION_CONTINUE_SEARCH;
    const uintptr_t a = static_cast<uintptr_t>(er->ExceptionInformation[1]);
    if (a < r.lo || a - r.lo >= r.size) return EXCEPTION_CONTINUE_SEARCH;
    r.fault->host_addr = a;
    return EXCEPTION_EXECUTE_HANDLER;
}

}  // namespace

bool run_with_fault_guard(void (*fn)(void*), void* arg, const void* lo, uint64_t size, GuardedFault* fault) {
    const Range r{reinterpret_cast<uintptr_t>(lo), size, fault};
    __try {
        fn(arg);
    } __except (fault_filter(GetExceptionInformation(), r)) {
        return false;
    }
    return true;
}

uintptr_t host_stack_floor(size_t reserve) {
    ULONG_PTR low = 0, high = 0;
    GetCurrentThreadStackLimits(&low, &high);
    return static_cast<uintptr_t>(low) + reserve;
}

#else  // POSIX

namespace {

struct Guard {
    sigjmp_buf jb;
    uintptr_t lo;
    uint64_t size;
    uintptr_t addr;
    Guard* prev;
};

thread_local Guard* t_guard = nullptr;

struct sigaction g_old_segv;
struct sigaction g_old_bus;
std::once_flag g_install_once;

// Passes a fault that is not ours to whatever handled it before.
void chain(int sig, siginfo_t* si, void* uc) {
    const struct sigaction& old = sig == SIGBUS ? g_old_bus : g_old_segv;
    if (old.sa_flags & SA_SIGINFO) {
        if (old.sa_sigaction) {
            old.sa_sigaction(sig, si, uc);
            return;
        }
    } else if (old.sa_handler != SIG_DFL && old.sa_handler != SIG_IGN) {
        old.sa_handler(sig);
        return;
    }
    // Default action: returning re-runs the faulting instruction, which now ends the process.
    struct sigaction dfl {};
    dfl.sa_handler = SIG_DFL;
    sigemptyset(&dfl.sa_mask);
    sigaction(sig, &dfl, nullptr);
}

void on_fault(int sig, siginfo_t* si, void* uc) {
    Guard* g = t_guard;
    const uintptr_t a = reinterpret_cast<uintptr_t>(si->si_addr);
    if (g && a >= g->lo && a - g->lo < g->size) {
        g->addr = a;
        siglongjmp(g->jb, 1);  // restores the signal mask saved by sigsetjmp(..., 1)
    }
    chain(sig, si, uc);
}

void install_handlers() {
    struct sigaction sa {};
    sa.sa_sigaction = on_fault;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGSEGV, &sa, &g_old_segv);
    sigaction(SIGBUS, &sa, &g_old_bus);
}

// The handler runs on an alternate stack, so a fault that happens with little host stack left
// can still be handled. One per thread, released when the thread ends.
class AltStack {
public:
    AltStack() {
        stack_t cur{};
        if (sigaltstack(nullptr, &cur) == 0 && !(cur.ss_flags & SS_DISABLE)) return;  // the host app set one
        size_ = kSize;
        mem_ = mmap(nullptr, size_, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
        if (mem_ == MAP_FAILED) {
            mem_ = nullptr;
            return;
        }
        stack_t ss{};
        ss.ss_sp = mem_;
        ss.ss_size = size_;
        ss.ss_flags = 0;
        if (sigaltstack(&ss, nullptr) != 0) {
            munmap(mem_, size_);
            mem_ = nullptr;
        }
    }
    ~AltStack() {
        if (!mem_) return;
        stack_t ss{};
        ss.ss_flags = SS_DISABLE;
        sigaltstack(&ss, nullptr);
        munmap(mem_, size_);
    }
    AltStack(const AltStack&) = delete;
    AltStack& operator=(const AltStack&) = delete;

private:
    static constexpr size_t kSize = 64 * 1024;
    void* mem_ = nullptr;
    size_t size_ = 0;
};

thread_local AltStack* t_alt = nullptr;

void ensure_alt_stack() {
    static thread_local AltStack alt;  // constructed on first use in each thread
    t_alt = &alt;
}

}  // namespace

bool run_with_fault_guard(void (*fn)(void*), void* arg, const void* lo, uint64_t size, GuardedFault* fault) {
    std::call_once(g_install_once, install_handlers);
    if (!t_alt) ensure_alt_stack();
    Guard g;
    g.lo = reinterpret_cast<uintptr_t>(lo);
    g.size = size;
    g.addr = 0;
    g.prev = t_guard;
    if (sigsetjmp(g.jb, 1) != 0) {
        t_guard = g.prev;
        fault->host_addr = g.addr;
        return false;
    }
    t_guard = &g;
    fn(arg);
    t_guard = g.prev;
    return true;
}

uintptr_t host_stack_floor(size_t reserve) {
#if defined(__APPLE__)
    pthread_t t = pthread_self();
    const uintptr_t top = reinterpret_cast<uintptr_t>(pthread_get_stackaddr_np(t));  // highest address
    const size_t size = pthread_get_stacksize_np(t);
    if (!top || size <= reserve) return 0;
    return top - size + reserve;
#elif defined(__linux__)
    pthread_attr_t attr;
    if (pthread_getattr_np(pthread_self(), &attr) != 0) return 0;
    void* low = nullptr;
    size_t size = 0;
    const int rc = pthread_attr_getstack(&attr, &low, &size);
    pthread_attr_destroy(&attr);
    if (rc != 0 || !low || size <= reserve) return 0;
    return reinterpret_cast<uintptr_t>(low) + reserve;
#else
    (void)reserve;
    return 0;  // unknown: only the depth limit applies
#endif
}

#endif

}  // namespace pemu
