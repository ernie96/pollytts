#include "process.h"

#include "coverage.h"
#include "kuser_page.h"

#include <cstdio>
#include <cstring>
#include <random>
#include <thread>

namespace pemu {

namespace {

constexpr uint32_t kExeBase = 0x00400000;
constexpr uint32_t kInterpHint = 0x40000000;
constexpr uint32_t kStackTop = 0xbf000000;
constexpr uint32_t kStackSize = 16 * 1024 * 1024;

// ARM HWCAP: half thumb fastmult vfp edsp neon vfpv3 tls vfpv4 idiva idivt vfpd32.
constexpr uint32_t kHwcap = 2 | 4 | 16 | 64 | 128 | 4096 | 8192 | 32768 | 65536 | 131072 | 262144 | 524288;

enum Auxv : uint32_t {
    AT_NULL = 0, AT_PHDR = 3, AT_PHENT = 4, AT_PHNUM = 5, AT_PAGESZ = 6, AT_BASE = 7, AT_FLAGS = 8,
    AT_ENTRY = 9, AT_UID = 11, AT_EUID = 12, AT_GID = 13, AT_EGID = 14, AT_PLATFORM = 15,
    AT_HWCAP = 16, AT_CLKTCK = 17, AT_SECURE = 23, AT_RANDOM = 25, AT_HWCAP2 = 26, AT_EXECFN = 31,
};

// ARM user-mode CPSR, Thumb bit.
constexpr uint32_t kCpsrUser = 0x10;
constexpr uint32_t kCpsrThumb = 0x20;

}  // namespace

Process::Process(ProcessConfig cfg) : cfg_(std::move(cfg)) {
    cwd_ = cfg_.cwd.empty() ? "/" : cfg_.cwd;
    if (!cfg_.stdin_channel) cfg_.stdin_channel = std::make_shared<InputChannel>();
}

Process::~Process() {
    cpu_.reset();  // before mem_: the backend observes guest memory
}

uint32_t Process::reg(int r) const { return cpu_->reg(r); }

void Process::set_reg(int r, uint32_t v) { cpu_->set_reg(r, v); }

bool Process::setup_cpu(std::string& error) {
    mem_ = std::make_unique<GuestMemory>();
    if (!mem_->ok()) {
        error = "cannot reserve 4 GiB of address space for guest memory";
        return false;
    }
    const char* which = std::getenv("PEMU_CPU");
    std::string backend = which ? which : "dynarmic";
    if (backend == "unicorn") {
        cpu_ = make_unicorn_backend(*mem_, error);
    } else if (backend == "aot") {
        cpu_ = make_aot_backend(*mem_, error);
    } else {
        cpu_ = make_dynarmic_backend(*mem_, error);
    }
    if (!cpu_) return false;
    cpu_->on_svc = [this] { on_syscall(); };
    return true;
}

bool Process::setup_kuser_page() {
    // Linux "kuser helpers"; see kuser_page.h.
    if (!mem_->map_fixed(kuser::kAddr, kuser::kSize, kProtRead | kProtExec)) return false;
    const auto page = kuser::page();
    if (!mem_->write(kuser::kAddr, page.data(), page.size())) return false;
    coverage::record_map(kuser::kAddr, kuser::kSize, 0, kuser::kPath);
    cpu_->on_exec_map(kuser::kAddr, kuser::kSize, 0, kuser::kPath);
    return true;
}

bool Process::setup_stack(const LoadedElf& exe, const LoadedElf* interp, uint32_t& sp_out) {
    const uint32_t bottom = kStackTop - kStackSize;
    if (!mem_->map_fixed(bottom, kStackSize, kProtRead | kProtWrite)) return false;
    uint32_t sp = kStackTop - 16;

    auto push_bytes = [&](const void* data, size_t n) {
        sp -= static_cast<uint32_t>(n);
        mem_->write(sp, data, n);
        return sp;
    };
    auto push_str = [&](const std::string& s) { return push_bytes(s.c_str(), s.size() + 1); };

    uint32_t execfn = push_str(cfg_.exe);
    std::vector<uint32_t> argv_ptrs, env_ptrs;
    for (const auto& a : cfg_.argv) argv_ptrs.push_back(push_str(a));
    for (const auto& e : cfg_.env) env_ptrs.push_back(push_str(e));
    uint32_t platform = push_str("v7l");
    uint8_t random_bytes[16];
    std::random_device rd;
    for (auto& b : random_bytes) b = static_cast<uint8_t>(rd());
    uint32_t random_ptr = push_bytes(random_bytes, sizeof(random_bytes));

    std::vector<uint32_t> auxv = {
        AT_PHDR, exe.phdr, AT_PHENT, exe.phent, AT_PHNUM, exe.phnum, AT_PAGESZ, kPageSize,
        AT_BASE, interp ? interp->load_bias : 0, AT_FLAGS, 0, AT_ENTRY, exe.entry,
        AT_UID, 1000, AT_EUID, 1000, AT_GID, 1000, AT_EGID, 1000, AT_PLATFORM, platform,
        AT_HWCAP, kHwcap, AT_HWCAP2, 0, AT_CLKTCK, 100, AT_SECURE, 0, AT_RANDOM, random_ptr,
        AT_EXECFN, execfn, AT_NULL, 0,
    };
    std::vector<uint32_t> table;
    table.push_back(static_cast<uint32_t>(argv_ptrs.size()));
    table.insert(table.end(), argv_ptrs.begin(), argv_ptrs.end());
    table.push_back(0);
    table.insert(table.end(), env_ptrs.begin(), env_ptrs.end());
    table.push_back(0);
    table.insert(table.end(), auxv.begin(), auxv.end());

    sp -= static_cast<uint32_t>(table.size() * 4);
    sp &= ~15u;
    mem_->write(sp, table.data(), table.size() * 4);
    sp_out = sp;
    return true;
}

bool Process::load(std::string& error) {
    if (!setup_cpu(error)) return false;
    vfs_ = std::make_unique<Vfs>(cfg_.mounts, cfg_.exe);
    if (!setup_kuser_page()) {
        error = "cannot map kuser helper page";
        return false;
    }
    auto exe_host = vfs_->to_host(cfg_.exe);
    if (!exe_host) {
        error = "executable not under any mount: " + cfg_.exe;
        return false;
    }
    auto exe = load_elf(*mem_, *exe_host, kExeBase, error);
    if (!exe) return false;
    mem_->set_brk_start(exe->end);
    note_exec_segments(*exe, cfg_.exe);

    std::optional<LoadedElf> interp;
    if (!exe->interp.empty()) {
        auto interp_host = vfs_->to_host(exe->interp);
        if (!interp_host) {
            error = "interpreter not under any mount: " + exe->interp;
            return false;
        }
        interp = load_elf(*mem_, *interp_host, kInterpHint, error);
        if (!interp) return false;
        note_exec_segments(*interp, exe->interp);
    }

    uint32_t sp = 0;
    if (!setup_stack(*exe, interp ? &*interp : nullptr, sp)) {
        error = "cannot set up the stack";
        return false;
    }
    uint32_t entry = interp ? interp->entry : exe->entry;
    // CPSR first: switching to user mode banks SP/LR, so registers set before it would be lost.
    set_reg(kCpsr, kCpsrUser | ((entry & 1) ? kCpsrThumb : 0));
    set_reg(kSp, sp);
    set_reg(kR0, 0);
    set_reg(kPc, entry & ~1u);

    auto main_thread = std::make_unique<GuestThread>();
    main_thread->tid = next_tid_++;
    current_ = loaded_ = main_thread.get();
    threads_.push_back(std::move(main_thread));
    return true;
}

void Process::note_exec_segments(const LoadedElf& elf, const std::string& guest_path) {
    for (const auto& seg : elf.exec_segments) {
        coverage::record_map(seg.addr, seg.len, seg.offset, guest_path);
        cpu_->on_exec_map(seg.addr, seg.len, seg.offset, guest_path);
    }
}

void Process::request_kill() {
    kill_requested_ = true;
    cfg_.stdin_channel->wake();
    if (cpu_) cpu_->stop();
}

// ---------------------------------------------------------------------------------------------
// Scheduling. Guest threads are green threads: only one runs inside Unicorn at a time, and the
// CPU switches only when the running thread blocks, yields, or exits.

void Process::block_current(ThreadState s, std::optional<Clock::time_point> deadline,
                            int32_t timeout_result) {
    current_->state = s;
    current_->deadline = deadline;
    current_->timeout_result = timeout_result;
    switch_out();
}

void Process::switch_out() {
    switch_requested_ = true;
    cpu_->stop();
}

int Process::wake_futex(uint32_t addr, int count, uint32_t bitset) {
    int woken = 0;
    for (auto& t : threads_) {
        if (woken >= count) break;
        if (t->state == ThreadState::FutexWait && t->futex_addr == addr && (t->futex_bitset & bitset)) {
            t->state = ThreadState::Runnable;
            t->deadline.reset();
            t->resume_r0 = 0;
            ++woken;
        }
    }
    return woken;
}

void Process::finish_thread(GuestThread& t) {
    t.state = ThreadState::Dead;
    if (t.clear_tid_addr) {
        mem_->write_u32(t.clear_tid_addr, 0);
        wake_futex(t.clear_tid_addr, 1, 0xffffffff);
    }
}

void Process::update_blocked(Clock::time_point now) {
    for (auto& t : threads_) {
        if (t->state == ThreadState::Runnable || t->state == ThreadState::Dead) continue;
        if (t->state == ThreadState::ReadWait && cfg_.stdin_channel->readable()) {
            GuestThread* saved = current_;
            current_ = t.get();
            int64_t r = do_read(0, t->io_buf, t->io_count, false);
            current_ = saved;
            t->state = ThreadState::Runnable;
            t->resume_r0 = static_cast<int32_t>(r);
            continue;
        }
        if (t->state == ThreadState::PollWait) {
            int ready = poll_ready(t->io_buf, t->io_count, false);
            if (ready > 0) {
                t->state = ThreadState::Runnable;
                t->resume_r0 = poll_ready(t->io_buf, t->io_count, true);
                continue;
            }
        }
        if (t->deadline && now >= *t->deadline) {
            if (t->state == ThreadState::PollWait) poll_ready(t->io_buf, t->io_count, true);
            t->state = ThreadState::Runnable;
            t->resume_r0 = t->timeout_result;
            t->deadline.reset();
        }
    }
}

Process::GuestThread* Process::pick_runnable() {
    update_blocked(Clock::now());
    const size_t n = threads_.size();
    for (size_t i = 0; i < n; ++i) {
        GuestThread* t = threads_[(rr_index_ + i) % n].get();
        if (t->state == ThreadState::Runnable) {
            rr_index_ = (rr_index_ + i + 1) % n;
            return t;
        }
    }
    return nullptr;
}

bool Process::wait_for_event() {
    std::optional<Clock::time_point> earliest;
    bool waits_on_input = false;
    bool any_blocked = false;
    for (auto& t : threads_) {
        if (t->state == ThreadState::Runnable || t->state == ThreadState::Dead) continue;
        any_blocked = true;
        if (t->state == ThreadState::ReadWait || t->state == ThreadState::PollWait) waits_on_input = true;
        if (t->deadline && (!earliest || *t->deadline < *earliest)) earliest = t->deadline;
    }
    if (!any_blocked) return false;
    if (!earliest && !waits_on_input) return false;  // deadlock: nothing can ever wake
    auto until = earliest.value_or(Clock::now() + std::chrono::hours(24));
    if (waits_on_input) {
        cfg_.stdin_channel->wait_until(until);
    } else {
        std::this_thread::sleep_until(until);
    }
    return true;
}

int Process::run() {
    while (!exited_) {
        if (kill_requested_) return 143;
        GuestThread* t = pick_runnable();
        if (!t) {
            if (!wait_for_event()) {
                std::fprintf(stderr, "pemu: all guest threads are blocked with nothing to wake them\n");
                return 134;
            }
            continue;
        }
        if (t != loaded_) {
            cpu_->save(loaded_->ctx);
            cpu_->load(t->ctx);
            loaded_ = t;
            if (cfg_.trace_syscalls) {
                std::fprintf(stderr, "pemu: switch to %d pc=0x%08x sp=0x%08x tls=0x%08x cpsr=0x%08x\n", t->tid,
                             reg(kPc), reg(kSp), reg(kTls), reg(kCpsr));
            }
        }
        current_ = t;
        if (t->resume_r0) {
            set_reg(kR0, static_cast<uint32_t>(*t->resume_r0));
            t->resume_r0.reset();
        }
        switch_requested_ = false;
        CpuFault fault;
        bool ok = cpu_->run(fault);
        if (exited_) break;
        if (kill_requested_) return 143;
        if (!ok) {
            std::fprintf(stderr, "pemu: guest crashed (%s): %s at pc=0x%08x lr=0x%08x addr=0x%08llx tid=%d\n",
                         cpu_->name(), fault.what.c_str(), reg(kPc), reg(kLr),
                         static_cast<unsigned long long>(fault.addr), current_->tid);
            return 139;
        }
        // Without a switch request the backend returned for its own reasons (Dynarmic halts after a
        // code-cache invalidation inside a callback); the same thread simply continues.
    }
    return exit_status_;
}

}  // namespace pemu
