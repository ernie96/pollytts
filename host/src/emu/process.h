// One emulated 32-bit ARM Linux process: loader, green threads, and the system call layer.
#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "cpu_backend.h"
#include "elf_loader.h"
#include "guest_memory.h"
#include "io_channel.h"
#include "vfs.h"

namespace pemu {

struct ProcessConfig {
    std::vector<Mount> mounts;
    std::string exe;                   // guest path of the executable
    std::vector<std::string> argv;     // argv[0] included
    std::vector<std::string> env;      // "NAME=value"
    std::string cwd = "/";
    std::function<void(const void*, size_t)> on_stdout;
    std::function<void(const void*, size_t)> on_stderr;
    std::shared_ptr<InputChannel> stdin_channel;
    bool trace_syscalls = false;
};

// Called for guest system calls numbered kHostCallBase and up (the native TFLite bridge).
// Returns the value for r0. args are r0..r6.
using HostCallHandler = std::function<uint32_t(uint32_t number, const uint32_t args[7], GuestMemory& mem)>;
constexpr uint32_t kHostCallBase = 0x5000;
constexpr uint32_t kHostCallEnd = 0x6000;  // exclusive; ARM private calls start at 0xf0000

class Process {
public:
    using Clock = std::chrono::steady_clock;

    explicit Process(ProcessConfig cfg);
    ~Process();
    Process(const Process&) = delete;
    Process& operator=(const Process&) = delete;

    bool load(std::string& error);
    // Runs until the guest exits; returns its exit status (128+signal for crashes).
    int run();
    // Asks a running guest to stop (thread-safe). run() returns 143.
    void request_kill();

    void set_host_call_handler(HostCallHandler h) { host_call_ = std::move(h); }
    GuestMemory& memory() { return *mem_; }

private:
    enum class ThreadState { Runnable, FutexWait, Sleep, ReadWait, PollWait, Dead };

    struct GuestThread {
        int tid = 0;
        CpuContext ctx;
        ThreadState state = ThreadState::Runnable;
        std::optional<Clock::time_point> deadline;
        int32_t timeout_result = 0;     // r0 when the deadline passes
        uint32_t futex_addr = 0;
        uint32_t futex_bitset = 0xffffffff;
        uint32_t clear_tid_addr = 0;
        uint32_t io_buf = 0;            // ReadWait: buffer; PollWait: pollfd array
        uint32_t io_count = 0;          // ReadWait: byte count; PollWait: nfds
        std::optional<int32_t> resume_r0;  // value to put in r0 when it next runs
    };

    // Startup.
    bool setup_cpu(std::string& error);
    bool setup_kuser_page();
    bool setup_stack(const LoadedElf& exe, const LoadedElf* interp, uint32_t& sp);
    void note_exec_segments(const LoadedElf& elf, const std::string& guest_path);

    // Scheduling (process.cpp).
    GuestThread* pick_runnable();
    void update_blocked(Clock::time_point now);
    bool wait_for_event();
    void block_current(ThreadState s, std::optional<Clock::time_point> deadline, int32_t timeout_result);
    void switch_out();
    void finish_thread(GuestThread& t);
    int wake_futex(uint32_t addr, int count, uint32_t bitset);

    // System calls (syscalls_*.cpp).
    void on_syscall();
    int64_t dispatch(uint32_t nr, const uint32_t a[7]);
    int64_t sys_fs(uint32_t nr, const uint32_t a[7], bool& handled);
    int64_t sys_mem(uint32_t nr, const uint32_t a[7], bool& handled);
    int64_t sys_thread(uint32_t nr, const uint32_t a[7], bool& handled);
    int64_t sys_time(uint32_t nr, const uint32_t a[7], bool& handled);

    int64_t do_read(int fd, uint32_t buf, uint32_t count, bool may_block);
    int64_t do_write(int fd, uint32_t buf, uint32_t count);
    int64_t do_ppoll(uint32_t fds, uint32_t nfds, std::optional<Clock::time_point> deadline);
    int poll_ready(uint32_t fds, uint32_t nfds, bool write_back);
    int64_t do_futex(uint32_t addr, int op, uint32_t val, uint32_t timeout, uint32_t addr2,
                     uint32_t val3, bool time64);
    int64_t do_clone(const uint32_t a[7]);
    int64_t do_mmap(uint32_t addr, uint32_t len, int prot, int flags, int fd, uint64_t offset);
    int64_t write_stat64(uint32_t addr, const GuestStat& st);
    int64_t write_statx(uint32_t addr, const GuestStat& st);
    std::optional<Clock::time_point> read_timeout(uint32_t addr, bool time64, bool absolute,
                                                  bool realtime) const;
    std::string guest_path(int dirfd, const std::string& p) const;

    uint32_t reg(int r) const;
    void set_reg(int r, uint32_t v);
    void log_syscall(uint32_t nr, const uint32_t a[7], int64_t ret) const;

    ProcessConfig cfg_;
    std::unique_ptr<GuestMemory> mem_;
    std::unique_ptr<CpuBackend> cpu_;
    std::unique_ptr<Vfs> vfs_;
    HostCallHandler host_call_;

    std::vector<std::unique_ptr<GuestThread>> threads_;
    GuestThread* current_ = nullptr;
    GuestThread* loaded_ = nullptr;  // thread whose registers are in the CPU
    int next_tid_ = 1000;
    size_t rr_index_ = 0;

    bool switch_requested_ = false;
    bool exited_ = false;
    int exit_status_ = 0;
    std::atomic<bool> kill_requested_{false};
    std::string cwd_;
};

}  // namespace pemu
