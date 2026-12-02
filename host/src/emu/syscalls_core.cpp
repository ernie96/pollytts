// System call entry, threads (clone/futex/exit), time, signals and process identity.
#include <chrono>
#include <cstdio>
#include <cstring>
#include <random>
#include <set>

#include "process.h"
#include "syscall_numbers.h"

namespace pemu {

namespace {

constexpr int kFutexWait = 0, kFutexWake = 1, kFutexRequeue = 3, kFutexCmpRequeue = 4,
              kFutexWaitBitset = 9, kFutexWakeBitset = 10;
constexpr int kFutexPrivate = 128, kFutexClockRealtime = 256;
constexpr uint32_t kFutexBitsetAny = 0xffffffff;

constexpr uint32_t kCloneVm = 0x100, kCloneSetTls = 0x80000, kCloneParentSetTid = 0x100000,
                   kCloneChildClearTid = 0x200000, kCloneChildSetTid = 0x1000000;

constexpr int kClockRealtime = 0, kClockRealtimeCoarse = 5, kTimerAbsTime = 1;
constexpr int kSigAbrt = 6, kSigKill = 9, kSigSegv = 11;

int64_t realtime_ns() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::system_clock::now().time_since_epoch()).count();
}
int64_t monotonic_ns() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::steady_clock::now().time_since_epoch()).count();
}

}  // namespace

void Process::on_syscall() {
    uint32_t a[7];
    for (int i = 0; i < 7; ++i) a[i] = reg(kR0 + i);
    uint32_t nr = reg(kR7);
    int64_t ret = dispatch(nr, a);
    if (cfg_.trace_syscalls) log_syscall(nr, a, ret);
    // A blocking call that switched threads gets its result later through resume_r0.
    if (!(switch_requested_ && current_->state != ThreadState::Runnable)) {
        set_reg(kR0, static_cast<uint32_t>(ret));
    }
}

void Process::log_syscall(uint32_t nr, const uint32_t a[7], int64_t ret) const {
    // Calls whose first or second argument is a path: show it.
    int path_arg = -1;
    switch (nr) {
        case sysno::kOpen: case sysno::kStat64: case sysno::kLstat64: case sysno::kAccess:
        case sysno::kChdir: case sysno::kReadlink: case sysno::kExecve:
            path_arg = 0;
            break;
        case sysno::kOpenat: case sysno::kFstatat64: case sysno::kReadlinkat: case sysno::kFaccessat:
        case sysno::kFaccessat2: case sysno::kStatx: case sysno::kMkdirat: case sysno::kUnlinkat:
            path_arg = 1;
            break;
        default:
            break;
    }
    std::string path;
    if (path_arg >= 0) path = " \"" + mem_->read_cstr(a[path_arg], 512).value_or("?") + "\"";
    std::fprintf(stderr, "[%d] syscall %u(0x%x, 0x%x, 0x%x, 0x%x)%s = %lld%s\n", current_->tid, nr, a[0],
                 a[1], a[2], a[3], path.c_str(), static_cast<long long>(ret),
                 (switch_requested_ && current_->state != ThreadState::Runnable) ? " (blocked)" : "");
}

int64_t Process::dispatch(uint32_t nr, const uint32_t a[7]) {
    if (nr >= kHostCallBase && nr < kHostCallEnd && host_call_) {
        return static_cast<int32_t>(host_call_(nr, a, *mem_));
    }
    bool handled = false;
    int64_t r = sys_fs(nr, a, handled);
    if (handled) return r;
    r = sys_mem(nr, a, handled);
    if (handled) return r;
    r = sys_time(nr, a, handled);
    if (handled) return r;
    r = sys_thread(nr, a, handled);
    if (handled) return r;

    static std::set<uint32_t> reported;
    if (reported.insert(nr).second) {
        std::fprintf(stderr, "pemu: unsupported syscall %u (returning ENOSYS)\n", nr);
    }
    return -err::kNoSys;
}

std::optional<Process::Clock::time_point> Process::read_timeout(uint32_t addr, bool time64,
                                                                bool absolute, bool realtime) const {
    if (addr == 0) return std::nullopt;
    int64_t sec = 0, nsec = 0;
    if (time64) {
        int64_t ts[2];
        if (!mem_->read(addr, ts, sizeof(ts))) return Clock::now();
        sec = ts[0];
        nsec = ts[1];
    } else {
        int32_t ts[2];
        if (!mem_->read(addr, ts, sizeof(ts))) return Clock::now();
        sec = ts[0];
        nsec = ts[1];
    }
    int64_t ns = sec * 1000000000LL + nsec;
    if (absolute) ns -= realtime ? realtime_ns() : monotonic_ns();
    if (ns < 0) ns = 0;
    return Clock::now() + std::chrono::nanoseconds(ns);
}

int64_t Process::do_futex(uint32_t addr, int op, uint32_t val, uint32_t timeout, uint32_t addr2,
                          uint32_t val3, bool time64) {
    const int cmd = op & ~(kFutexPrivate | kFutexClockRealtime);
    const bool realtime = (op & kFutexClockRealtime) != 0;
    switch (cmd) {
        case kFutexWait:
        case kFutexWaitBitset: {
            uint32_t cur = 0;
            if (!mem_->read_u32(addr, cur)) return -err::kFault;
            if (cur != val) return -err::kAgain;
            bool absolute = cmd == kFutexWaitBitset;
            auto deadline = read_timeout(timeout, time64, absolute, realtime);
            current_->futex_addr = addr;
            current_->futex_bitset = cmd == kFutexWaitBitset ? val3 : kFutexBitsetAny;
            block_current(ThreadState::FutexWait, deadline, -err::kTimedOut);
            return 0;
        }
        case kFutexWake:
            return wake_futex(addr, static_cast<int>(val), kFutexBitsetAny);
        case kFutexWakeBitset:
            return wake_futex(addr, static_cast<int>(val), val3);
        case kFutexRequeue:
        case kFutexCmpRequeue: {
            if (cmd == kFutexCmpRequeue) {
                uint32_t cur = 0;
                if (!mem_->read_u32(addr, cur)) return -err::kFault;
                if (cur != val3) return -err::kAgain;
            }
            int woken = wake_futex(addr, static_cast<int>(val), kFutexBitsetAny);
            uint32_t requeue_max = timeout;  // val2 travels in the timeout slot
            uint32_t moved = 0;
            for (auto& t : threads_) {
                if (moved >= requeue_max) break;
                if (t->state == ThreadState::FutexWait && t->futex_addr == addr) {
                    t->futex_addr = addr2;
                    ++moved;
                }
            }
            return woken + static_cast<int64_t>(moved);
        }
        default:
            std::fprintf(stderr, "pemu: unsupported futex op %d\n", op);
            return -err::kNoSys;
    }
}

int64_t Process::do_clone(const uint32_t a[7]) {
    const uint32_t flags = a[0], stack = a[1], ptid = a[2], tls = a[3], ctid = a[4];
    if (!(flags & kCloneVm)) return -err::kNoSys;  // fork/vfork: no separate processes
    auto t = std::make_unique<GuestThread>();
    t->tid = next_tid_++;
    cpu_->save(t->ctx);
    t->ctx.regs[kR0] = 0;
    if (stack) t->ctx.regs[kSp] = stack;
    if (flags & kCloneSetTls) t->ctx.tls = tls;
    uint32_t tid = static_cast<uint32_t>(t->tid);
    if (flags & kCloneParentSetTid) mem_->write_u32(ptid, tid);
    if (flags & kCloneChildSetTid) mem_->write_u32(ctid, tid);
    if (flags & kCloneChildClearTid) t->clear_tid_addr = ctid;
    threads_.push_back(std::move(t));
    return tid;
}

int64_t Process::sys_thread(uint32_t nr, const uint32_t a[7], bool& handled) {
    handled = true;
    switch (nr) {
        case sysno::kExit: {
            finish_thread(*current_);
            bool any_alive = false;
            for (auto& t : threads_) any_alive |= t->state != ThreadState::Dead;
            if (!any_alive) {
                exited_ = true;
                exit_status_ = static_cast<int>(a[0] & 0xff);
                cpu_->stop();
            } else {
                switch_out();
            }
            return 0;
        }
        case sysno::kExitGroup:
            exited_ = true;
            exit_status_ = static_cast<int>(a[0] & 0xff);
            cpu_->stop();
            return 0;
        case sysno::kClone:
            return do_clone(a);
        case sysno::kFork:
        case sysno::kVfork:
            return -err::kNoSys;
        case sysno::kExecve:
            return -err::kNoEnt;
        case sysno::kFutex:
            return do_futex(a[0], static_cast<int>(a[1]), a[2], a[3], a[4], a[5], false);
        case sysno::kFutexTime64:
            return do_futex(a[0], static_cast<int>(a[1]), a[2], a[3], a[4], a[5], true);
        case sysno::kSetTidAddress:
            current_->clear_tid_addr = a[0];
            return current_->tid;
        case sysno::kSetRobustList:
            return 0;
        case sysno::kRseq:
            return -err::kNoSys;
        case sysno::kGettid:
            return current_->tid;
        case sysno::kGetpid:
            return threads_.front()->tid;
        case sysno::kGetppid:
            return 1;
        case sysno::kGetuid32:
        case sysno::kGeteuid32:
        case sysno::kGetgid32:
        case sysno::kGetegid32:
            return 1000;
        case sysno::kSchedYield: {
            bool other = false;
            for (auto& t : threads_) other |= (t.get() != current_ && t->state == ThreadState::Runnable);
            if (other) switch_out();
            return 0;
        }
        case sysno::kSchedGetaffinity: {
            uint32_t mask = 1;
            if (a[1] < 4 || !mem_->write_u32(a[2], mask)) return -err::kInval;
            return 4;
        }
        case sysno::kSchedSetaffinity:
        case sysno::kSchedSetscheduler:
        case sysno::kSetpriority:
            return 0;
        case sysno::kKill:
        case sysno::kTkill:
        case sysno::kTgkill: {
            uint32_t sig = nr == sysno::kTgkill ? a[2] : a[1];
            if (sig == kSigAbrt || sig == kSigKill || sig == kSigSegv) {
                std::fprintf(stderr, "pemu: guest raised signal %u\n", sig);
                exited_ = true;
                exit_status_ = 128 + static_cast<int>(sig);
                cpu_->stop();
            }
            return 0;
        }
        case sysno::kSigaction:
            return 0;
        case sysno::kRtSigaction: {
            if (a[2]) {
                uint8_t zero[20] = {};
                mem_->write(a[2], zero, sizeof(zero));
            }
            return 0;
        }
        case sysno::kRtSigprocmask: {
            if (a[2]) {
                uint8_t zero[8] = {};
                mem_->write(a[2], zero, sizeof(zero));
            }
            return 0;
        }
        case sysno::kSigaltstack: {
            if (a[1]) {
                const uint32_t disabled[3] = {0, 2 /* SS_DISABLE */, 0};
                mem_->write(a[1], disabled, sizeof(disabled));
            }
            return 0;
        }
        case sysno::kPrctl:
            return a[0] == 15 /* PR_SET_NAME */ || a[0] == 16 /* PR_GET_NAME */ ? 0 : -err::kInval;
        case sysno::kPersonality:
            return 0;
        case sysno::kArmSetTls:
            set_reg(kTls, a[0]);
            return 0;
        case sysno::kArmCacheflush:
        case sysno::kMembarrier:
            return 0;
        case sysno::kGetrandom: {
            std::vector<uint8_t> buf(a[1]);
            std::random_device rd;
            for (auto& b : buf) b = static_cast<uint8_t>(rd());
            return mem_->write(a[0], buf.data(), buf.size()) ? static_cast<int64_t>(a[1]) : -err::kFault;
        }
        case sysno::kUname: {
            char u[6][65] = {};
            std::strcpy(u[0], "Linux");
            std::strcpy(u[1], "pollytts");
            std::strcpy(u[2], "5.15.0");
            std::strcpy(u[3], "#1 SMP");
            std::strcpy(u[4], "armv7l");
            return mem_->write(a[0], u, sizeof(u)) ? 0 : -err::kFault;
        }
        case sysno::kUgetrlimit:
        case sysno::kPrlimit64: {
            uint32_t resource = nr == sysno::kPrlimit64 ? a[1] : a[0];
            uint32_t out = nr == sysno::kPrlimit64 ? a[3] : a[1];
            if (!out) return 0;
            uint64_t cur = resource == 3 ? 8ull << 20 : (resource == 7 ? 1024 : ~0ull);
            if (nr == sysno::kPrlimit64) {
                uint64_t lim[2] = {cur, resource == 7 ? 4096 : ~0ull};
                return mem_->write(out, lim, sizeof(lim)) ? 0 : -err::kFault;
            }
            uint32_t lim[2] = {static_cast<uint32_t>(cur), resource == 7 ? 4096u : 0xffffffffu};
            return mem_->write(out, lim, sizeof(lim)) ? 0 : -err::kFault;
        }
        case sysno::kSocket:
            return -err::kAfNoSupport;
        case sysno::kConnect:
            return -err::kBadF;
        case sysno::kUmask:
            return 022;
        default:
            handled = false;
            return 0;
    }
}

int64_t Process::sys_time(uint32_t nr, const uint32_t a[7], bool& handled) {
    handled = true;
    auto write_ts = [&](uint32_t addr, int64_t ns, bool time64) -> int64_t {
        if (time64) {
            int64_t ts[2] = {ns / 1000000000LL, ns % 1000000000LL};
            return mem_->write(addr, ts, sizeof(ts)) ? 0 : -err::kFault;
        }
        int32_t ts[2] = {static_cast<int32_t>(ns / 1000000000LL), static_cast<int32_t>(ns % 1000000000LL)};
        return mem_->write(addr, ts, sizeof(ts)) ? 0 : -err::kFault;
    };
    auto clock_ns = [&](uint32_t clk) {
        return (clk == kClockRealtime || clk == kClockRealtimeCoarse) ? realtime_ns() : monotonic_ns();
    };
    switch (nr) {
        case sysno::kClockGettime:
            return write_ts(a[1], clock_ns(a[0]), false);
        case sysno::kClockGettime64:
            return write_ts(a[1], clock_ns(a[0]), true);
        case sysno::kClockGetres:
        case sysno::kClockGetresTime64:
            return a[1] ? write_ts(a[1], 1, nr == sysno::kClockGetresTime64) : 0;
        case sysno::kGettimeofday: {
            if (!a[0]) return 0;
            int64_t ns = realtime_ns();
            int32_t tv[2] = {static_cast<int32_t>(ns / 1000000000LL), static_cast<int32_t>((ns / 1000) % 1000000)};
            return mem_->write(a[0], tv, sizeof(tv)) ? 0 : -err::kFault;
        }
        case sysno::kNanosleep: {
            auto deadline = read_timeout(a[0], false, false, false);
            if (deadline && *deadline > Clock::now()) block_current(ThreadState::Sleep, deadline, 0);
            return 0;
        }
        case sysno::kClockNanosleep:
        case sysno::kClockNanosleepTime64: {
            bool abs = (a[1] & kTimerAbsTime) != 0;
            auto deadline = read_timeout(a[2], nr == sysno::kClockNanosleepTime64, abs,
                                         a[0] == kClockRealtime);
            if (deadline && *deadline > Clock::now()) block_current(ThreadState::Sleep, deadline, 0);
            return 0;
        }
        case sysno::kPselect6:
        case sysno::kPselect6Time64: {
            // Only the "sleep" form (no descriptors) is used by the engines.
            if (a[0] == 0 || (!a[1] && !a[2] && !a[3])) {
                auto deadline = read_timeout(a[4], nr == sysno::kPselect6Time64, false, false);
                if (deadline && *deadline > Clock::now()) block_current(ThreadState::Sleep, deadline, 0);
                return 0;
            }
            return static_cast<int64_t>(a[0]);
        }
        case sysno::kPpoll:
        case sysno::kPpollTime64: {
            auto deadline = read_timeout(a[2], nr == sysno::kPpollTime64, false, false);
            return do_ppoll(a[0], a[1], a[2] ? deadline : std::nullopt);
        }
        case sysno::kPoll: {
            int32_t ms = static_cast<int32_t>(a[2]);
            std::optional<Clock::time_point> deadline;
            if (ms >= 0) deadline = Clock::now() + std::chrono::milliseconds(ms);
            return do_ppoll(a[0], a[1], deadline);
        }
        default:
            handled = false;
            return 0;
    }
}

}  // namespace pemu
