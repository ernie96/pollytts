// Dynarmic A32 backend. Guest memory is reached through a page table that points straight into
// GuestMemory's host reservation, so ordinary loads and stores never leave JIT code.
#include <cstdio>
#include <cstdlib>
#include <string>
#include <cstring>
#include <memory>

#include <dynarmic/interface/A32/a32.h>
#include <dynarmic/interface/A32/config.h>
#include <dynarmic/interface/A32/coprocessor.h>
#include <dynarmic/interface/exclusive_monitor.h>

#include "cpu_backend.h"
#include "guest_memory.h"

namespace pemu {

namespace {

using Dynarmic::A32::CoprocReg;
using Dynarmic::A32::Coprocessor;

constexpr uint32_t kHaltStop = static_cast<uint32_t>(Dynarmic::HaltReason::UserDefined1);

uint64_t cp15_nop(void*, uint32_t, uint32_t) { return 0; }

// CP15 as seen from user mode: the two thread ID registers and the legacy barrier operations.
class Cp15 final : public Coprocessor {
public:
    uint32_t tpidruro = 0;  // c13 c0 3, read-only from user mode (the TLS pointer)
    uint32_t tpidrurw = 0;  // c13 c0 2

    std::optional<Callback> CompileInternalOperation(bool, unsigned, CoprocReg, CoprocReg, CoprocReg,
                                                     unsigned) override {
        return std::nullopt;
    }
    CallbackOrAccessOneWord CompileSendOneWord(bool two, unsigned opc1, CoprocReg crn, CoprocReg crm,
                                               unsigned opc2) override {
        if (two || opc1 != 0) return std::monostate{};
        if (crn == CoprocReg::C7 && (crm == CoprocReg::C5 || crm == CoprocReg::C10)) {
            return Callback{&cp15_nop, std::nullopt};  // ISB / DSB / DMB (CP15 forms)
        }
        if (crn == CoprocReg::C13 && crm == CoprocReg::C0 && opc2 == 2) return &tpidrurw;
        return std::monostate{};
    }
    CallbackOrAccessTwoWords CompileSendTwoWords(bool, unsigned, CoprocReg) override { return std::monostate{}; }
    CallbackOrAccessOneWord CompileGetOneWord(bool two, unsigned opc1, CoprocReg crn, CoprocReg crm,
                                              unsigned opc2) override {
        if (two || opc1 != 0 || crn != CoprocReg::C13 || crm != CoprocReg::C0) return std::monostate{};
        if (opc2 == 3) return &tpidruro;
        if (opc2 == 2) return &tpidrurw;
        return std::monostate{};
    }
    CallbackOrAccessTwoWords CompileGetTwoWords(bool, unsigned, CoprocReg) override { return std::monostate{}; }
    std::optional<Callback> CompileLoadWords(bool, bool, CoprocReg, std::optional<uint8_t>) override {
        return std::nullopt;
    }
    std::optional<Callback> CompileStoreWords(bool, bool, CoprocReg, std::optional<uint8_t>) override {
        return std::nullopt;
    }
};

class DynarmicBackend final : public CpuBackend, public MemoryObserver, public Dynarmic::A32::UserCallbacks {
public:
    explicit DynarmicBackend(GuestMemory& mem)
        : mem_(mem),
          page_table_(std::make_unique<std::array<uint8_t*, Dynarmic::A32::UserConfig::NUM_PAGE_TABLE_ENTRIES>>()),
          cp15_(std::make_shared<Cp15>()),
          monitor_(1) {
        page_table_->fill(nullptr);
    }

    ~DynarmicBackend() override { mem_.set_observer(nullptr); }

    bool init(std::string& error) {
        if (!mem_.ok()) {
            error = "guest memory reservation failed";
            return false;
        }
        Dynarmic::A32::UserConfig cfg;
        cfg.callbacks = this;
        cfg.processor_id = 0;
        cfg.global_monitor = &monitor_;
        cfg.arch_version = Dynarmic::A32::ArchVersion::v7;
        cfg.page_table = page_table_.get();
        // Fastmem: JIT code reaches guest address A at host_base + A directly. Unmapped pages are
        // decommitted in the reservation, so a stray access faults, Dynarmic's handler catches it
        // and recompiles that block to use the page table (and our callbacks) instead.
        if (const char* fm = std::getenv("PEMU_FASTMEM"); !fm || std::string(fm) != "0") {
            cfg.fastmem_pointer = reinterpret_cast<uintptr_t>(mem_.host_base());
            cfg.recompile_on_fastmem_failure = true;
        }
        cfg.coprocessors[15] = cp15_;
        cfg.enable_cycle_counting = false;
        // Floating-point shortcuts: loose NaN handling, ignore non-standard FPSCR modes, faster
        // reciprocal estimates, and one emulated core (no global monitor). The engines only use
        // standard float math. Measured gain is small (Salli 22x -> 24x real time, Nina none), so they
        // are off unless PEMU_FAST_FP=1.
        if (const char* fp = std::getenv("PEMU_FAST_FP"); fp && std::string(fp) == "1") {
            using F = Dynarmic::OptimizationFlag;
            cfg.unsafe_optimizations = true;
            cfg.optimizations |= F::Unsafe_InaccurateNaN | F::Unsafe_IgnoreStandardFPCRValue |
                                 F::Unsafe_ReducedErrorFP | F::Unsafe_IgnoreGlobalMonitor;
        }
        cfg.define_unpredictable_behaviour = true;
        jit_ = std::make_unique<Dynarmic::A32::Jit>(cfg);
        mem_.set_observer(this);
        // Default FPSCR for Linux user space: round to nearest, no flush-to-zero, no default NaN.
        jit_->SetFpscr(0);
        return true;
    }

    const char* name() const override { return "dynarmic"; }

    uint32_t reg(int r) const override {
        if (r >= 0 && r < 16) return jit_->Regs()[static_cast<size_t>(r)];
        if (r == kCpsr) return jit_->Cpsr();
        if (r == kTls) return cp15_->tpidruro;
        return 0;
    }
    void set_reg(int r, uint32_t v) override {
        if (r >= 0 && r < 16) {
            jit_->Regs()[static_cast<size_t>(r)] = v;
        } else if (r == kCpsr) {
            jit_->SetCpsr(v);
        } else if (r == kTls) {
            cp15_->tpidruro = v;
        }
    }

    void save(CpuContext& c) override {
        c.regs = jit_->Regs();
        c.ext = jit_->ExtRegs();
        c.cpsr = jit_->Cpsr();
        c.fpscr = jit_->Fpscr();
        c.tls = cp15_->tpidruro;
    }
    void load(const CpuContext& c) override {
        jit_->Regs() = c.regs;
        jit_->ExtRegs() = c.ext;
        jit_->SetCpsr(c.cpsr);
        jit_->SetFpscr(c.fpscr);
        cp15_->tpidruro = c.tls;
        jit_->ClearExclusiveState();
    }

    bool run(CpuFault& fault) override {
        fault_ = &fault;
        jit_->Run();
        jit_->ClearHalt(Dynarmic::HaltReason::UserDefined1);
        fault_ = nullptr;
        return !fault.faulted;
    }

    void stop() override { jit_->HaltExecution(Dynarmic::HaltReason::UserDefined1); }
    void invalidate_code(uint32_t addr, uint32_t len) override { jit_->InvalidateCacheRange(addr, len); }

    // MemoryObserver: keep the page table in step with GuestMemory.
    void on_map(uint32_t addr, uint32_t len, int, uint8_t* host) override {
        for (uint32_t off = 0; off < len; off += kPageSize) {
            (*page_table_)[(addr + off) >> kPageShift] = host + off;
        }
        if (jit_) jit_->InvalidateCacheRange(addr, len);
    }
    void on_unmap(uint32_t addr, uint32_t len) override {
        for (uint32_t off = 0; off < len; off += kPageSize) {
            (*page_table_)[(addr + off) >> kPageShift] = nullptr;
        }
        if (jit_) jit_->InvalidateCacheRange(addr, len);
    }
    void on_protect(uint32_t addr, uint32_t len, int prot) override {
        // Protections are not enforced (the guest never relies on faults); executable changes
        // still drop translated code so self-written code is re-read.
        if (jit_ && (prot & kProtExec)) jit_->InvalidateCacheRange(addr, len);
    }

    // UserCallbacks. Only reached for unmapped pages, page-crossing accesses and code fetches.
    std::optional<uint32_t> MemoryReadCode(uint32_t vaddr) override {
        uint32_t v = 0;
        if (!mem_.read(vaddr, &v, 4)) return std::nullopt;
        return v;
    }
    uint8_t MemoryRead8(uint32_t a) override { return read_t<uint8_t>(a); }
    uint16_t MemoryRead16(uint32_t a) override { return read_t<uint16_t>(a); }
    uint32_t MemoryRead32(uint32_t a) override { return read_t<uint32_t>(a); }
    uint64_t MemoryRead64(uint32_t a) override { return read_t<uint64_t>(a); }
    void MemoryWrite8(uint32_t a, uint8_t v) override { write_t(a, v); }
    void MemoryWrite16(uint32_t a, uint16_t v) override { write_t(a, v); }
    void MemoryWrite32(uint32_t a, uint32_t v) override { write_t(a, v); }
    void MemoryWrite64(uint32_t a, uint64_t v) override { write_t(a, v); }
    bool MemoryWriteExclusive8(uint32_t a, uint8_t v, uint8_t e) override { return cas(a, v, e); }
    bool MemoryWriteExclusive16(uint32_t a, uint16_t v, uint16_t e) override { return cas(a, v, e); }
    bool MemoryWriteExclusive32(uint32_t a, uint32_t v, uint32_t e) override { return cas(a, v, e); }
    bool MemoryWriteExclusive64(uint32_t a, uint64_t v, uint64_t e) override { return cas(a, v, e); }

    void InterpreterFallback(uint32_t pc, size_t n) override {
        fail(pc, "instruction not supported by the JIT (" + std::to_string(n) + " instructions)");
    }
    void CallSVC(uint32_t) override {
        if (on_svc) on_svc();
    }
    void ExceptionRaised(uint32_t pc, Dynarmic::A32::Exception e) override {
        using E = Dynarmic::A32::Exception;
        switch (e) {
            case E::SendEvent:
            case E::SendEventLocal:
            case E::WaitForInterrupt:
            case E::WaitForEvent:
            case E::Yield:
            case E::PreloadData:
            case E::PreloadDataWithIntentToWrite:
            case E::PreloadInstruction:
                return;  // hints: nothing to do on one emulated core
            default:
                fail(pc, "CPU exception " + std::to_string(static_cast<int>(e)));
        }
    }
    void AddTicks(uint64_t) override {}
    uint64_t GetTicksRemaining() override { return ~uint64_t(0); }

private:
    void fail(uint32_t addr, std::string what) {
        if (fault_ && !fault_->faulted) {
            fault_->faulted = true;
            fault_->addr = addr;
            fault_->what = std::move(what);
        }
        jit_->HaltExecution(Dynarmic::HaltReason::UserDefined1);
    }
    template <typename T>
    T read_t(uint32_t a) {
        T v{};
        if (!mem_.read(a, &v, sizeof(T))) fail(a, "read from unmapped memory");
        return v;
    }
    template <typename T>
    void write_t(uint32_t a, T v) {
        if (!mem_.write(a, &v, sizeof(T))) fail(a, "write to unmapped memory");
    }
    template <typename T>
    bool cas(uint32_t a, T v, T expected) {
        T cur{};
        if (!mem_.read(a, &cur, sizeof(T))) {
            fail(a, "exclusive access to unmapped memory");
            return false;
        }
        if (cur != expected) return false;
        mem_.write(a, &v, sizeof(T));
        return true;
    }

    GuestMemory& mem_;
    std::unique_ptr<std::array<uint8_t*, Dynarmic::A32::UserConfig::NUM_PAGE_TABLE_ENTRIES>> page_table_;
    std::shared_ptr<Cp15> cp15_;
    Dynarmic::ExclusiveMonitor monitor_;
    std::unique_ptr<Dynarmic::A32::Jit> jit_;
    CpuFault* fault_ = nullptr;
};

}  // namespace

std::unique_ptr<CpuBackend> make_dynarmic_backend(GuestMemory& mem, std::string& error) {
    auto b = std::make_unique<DynarmicBackend>(mem);
    if (!b->init(error)) return nullptr;
    return b;
}

}  // namespace pemu
