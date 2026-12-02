// CPU backends for the emulated 32-bit ARM process. The process layer (loader, system calls,
// threads) is the same for every backend; only instruction execution differs.
//   unicorn  - Unicorn 2 (QEMU TCG with a software MMU). Slow but simple; kept as a reference.
//   dynarmic - Dynarmic A32 JIT with a direct page table. The fast one.
#pragma once

#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

namespace pemu {

class GuestMemory;

// Register ids used by the process layer.
enum CpuReg : int {
    kR0 = 0, kR1, kR2, kR3, kR4, kR5, kR6, kR7, kR8, kR9, kR10, kR11, kR12,
    kSp = 13, kLr = 14, kPc = 15,
    kCpsr = 16,
    kTls = 17,  // TPIDRURO (CP15 c13 c0 3), the user read-only thread pointer
};

// Everything needed to switch guest threads.
struct CpuContext {
    std::array<uint32_t, 16> regs{};
    std::array<uint32_t, 64> ext{};  // D0-D31 as 64 words
    uint32_t cpsr = 0;
    uint32_t fpscr = 0;
    uint32_t tls = 0;
};

struct CpuFault {
    bool faulted = false;
    uint64_t addr = 0;
    std::string what;
};

class CpuBackend {
public:
    virtual ~CpuBackend() = default;
    virtual const char* name() const = 0;

    virtual uint32_t reg(int r) const = 0;
    virtual void set_reg(int r, uint32_t v) = 0;
    virtual void save(CpuContext& ctx) = 0;
    virtual void load(const CpuContext& ctx) = 0;

    // Runs from the current PC until stop() is called or the guest faults.
    // Returns false on a fault (details in fault).
    virtual bool run(CpuFault& fault) = 0;
    // Ends run() after the current instruction. Safe from on_svc and from other host threads.
    virtual void stop() = 0;
    virtual void invalidate_code(uint32_t addr, uint32_t len) = 0;
    // An executable mapping of guest_path's bytes at file offset `offset` now lives at
    // [addr, addr+len). Only the AOT backend uses it (to find translated code).
    virtual void on_exec_map(uint32_t /*addr*/, uint32_t /*len*/, uint64_t /*offset*/,
                             const std::string& /*guest_path*/) {}

    // Called for every SVC; the process reads r7/r0-r6 and writes r0 through reg()/set_reg().
    std::function<void()> on_svc;
};

std::unique_ptr<CpuBackend> make_unicorn_backend(GuestMemory& mem, std::string& error);
std::unique_ptr<CpuBackend> make_dynarmic_backend(GuestMemory& mem, std::string& error);
// Ahead-of-time translated code (cpu_aot.cpp), with Dynarmic for blocks that were not translated.
std::unique_ptr<CpuBackend> make_aot_backend(GuestMemory& mem, std::string& error);

}  // namespace pemu
