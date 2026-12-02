// Unicorn 2 backend. Guest pages are host memory from GuestMemory, mapped with uc_mem_map_ptr.
#include <cstdio>

#include <unicorn/unicorn.h>

#include "coverage.h"
#include "cpu_backend.h"
#include "guest_memory.h"

namespace pemu {

namespace {

constexpr uint32_t kExcpSwi = 2;  // Unicorn ARM interrupt number for SVC
constexpr uint32_t kCpacrFullVfp = 0x00f00000;
constexpr uint32_t kFpexcEnable = 0x40000000;

uint32_t to_uc_prot(int prot) {
    uint32_t p = 0;
    if (prot & kProtRead) p |= UC_PROT_READ;
    if (prot & kProtWrite) p |= UC_PROT_WRITE;
    if (prot & kProtExec) p |= UC_PROT_EXEC;
    // PROT_NONE guard pages stay readable here; the guest never relies on faults from them.
    return p == 0 ? UC_PROT_READ : p;
}

int uc_reg_id(int r) {
    if (r >= kR0 && r <= kR12) return UC_ARM_REG_R0 + r;
    switch (r) {
        case kSp: return UC_ARM_REG_SP;
        case kLr: return UC_ARM_REG_LR;
        case kPc: return UC_ARM_REG_PC;
        case kCpsr: return UC_ARM_REG_CPSR;
        case kTls: return UC_ARM_REG_C13_C0_3;
        default: return UC_ARM_REG_INVALID;
    }
}

class UnicornBackend final : public CpuBackend, public MemoryObserver {
public:
    explicit UnicornBackend(GuestMemory& mem) : mem_(mem) {}

    ~UnicornBackend() override {
        coverage::flush();
        mem_.set_observer(nullptr);
        if (uc_) uc_close(uc_);
    }

    bool init(std::string& error) {
        if (uc_open(UC_ARCH_ARM, UC_MODE_ARM, &uc_) != UC_ERR_OK) {
            error = "uc_open failed";
            return false;
        }
        if (uc_ctl_set_cpu_model(uc_, UC_CPU_ARM_CORTEX_A15) != UC_ERR_OK) {
            error = "cannot select the Cortex-A15 CPU model";
            return false;
        }
        write_uc(UC_ARM_REG_C1_C0_2, kCpacrFullVfp);
        write_uc(UC_ARM_REG_FPEXC, kFpexcEnable);
        uc_hook_add(uc_, &intr_hook_, UC_HOOK_INTR, reinterpret_cast<void*>(&UnicornBackend::hook_intr), this, 1, 0);
        uc_hook_add(uc_, &invalid_hook_, UC_HOOK_MEM_INVALID,
                    reinterpret_cast<void*>(&UnicornBackend::hook_invalid), this, 1, 0);
        if (coverage::enabled()) {
            uc_hook_add(uc_, &block_hook_, UC_HOOK_BLOCK,
                        reinterpret_cast<void*>(&UnicornBackend::hook_block), this, 1, 0);
        }
        mem_.set_observer(this);
        return true;
    }

    const char* name() const override { return "unicorn"; }

    uint32_t reg(int r) const override {
        uint32_t v = 0;
        uc_reg_read(uc_, uc_reg_id(r), &v);
        return v;
    }
    void set_reg(int r, uint32_t v) override { write_uc(uc_reg_id(r), v); }

    void save(CpuContext& c) override {
        c.cpsr = reg(kCpsr);
        for (int i = 0; i < 16; ++i) c.regs[i] = reg(i);
        for (int i = 0; i < 32; ++i) {
            uint64_t d = 0;
            uc_reg_read(uc_, UC_ARM_REG_D0 + i, &d);
            c.ext[2 * i] = static_cast<uint32_t>(d);
            c.ext[2 * i + 1] = static_cast<uint32_t>(d >> 32);
        }
        uc_reg_read(uc_, UC_ARM_REG_FPSCR, &c.fpscr);
        c.tls = reg(kTls);
    }

    void load(const CpuContext& c) override {
        set_reg(kCpsr, c.cpsr);  // first: changing mode banks SP/LR
        for (int i = 0; i < 16; ++i) set_reg(i, c.regs[i]);
        for (int i = 0; i < 32; ++i) {
            uint64_t d = uint64_t(c.ext[2 * i]) | (uint64_t(c.ext[2 * i + 1]) << 32);
            uc_reg_write(uc_, UC_ARM_REG_D0 + i, &d);
        }
        uc_reg_write(uc_, UC_ARM_REG_FPSCR, &c.fpscr);
        set_reg(kTls, c.tls);
    }

    bool run(CpuFault& fault) override {
        fault_ = &fault;
        uint32_t pc = reg(kPc);
        bool thumb = (reg(kCpsr) & 0x20) != 0;
        stop_requested_ = false;
        uc_err e = uc_emu_start(uc_, thumb ? (pc | 1) : pc, 0, 0, 0);
        fault_ = nullptr;
        if (e != UC_ERR_OK && !fault.faulted) {
            fault.faulted = true;
            fault.what = uc_strerror(e);
        } else if (!fault.faulted && !stop_requested_) {
            // uc_emu_start(until = 0) also returns when the guest branches to address 0.
            fault.faulted = true;
            fault.what = "jump to address 0";
        }
        return !fault.faulted;
    }

    void stop() override {
        stop_requested_ = true;
        uc_emu_stop(uc_);
    }
    void invalidate_code(uint32_t, uint32_t) override {}  // Unicorn tracks writes to code itself

    // MemoryObserver
    void on_map(uint32_t addr, uint32_t len, int prot, uint8_t* host) override {
        uc_mem_map_ptr(uc_, addr, len, to_uc_prot(prot), host);
    }
    void on_unmap(uint32_t addr, uint32_t len) override { uc_mem_unmap(uc_, addr, len); }
    void on_protect(uint32_t addr, uint32_t len, int prot) override {
        uc_mem_protect(uc_, addr, len, to_uc_prot(prot));
    }

private:
    void write_uc(int id, uint32_t v) { uc_reg_write(uc_, id, &v); }

    static void hook_intr(uc_engine*, uint32_t intno, void* user) {
        auto* self = static_cast<UnicornBackend*>(user);
        if (intno != kExcpSwi) {
            if (self->fault_) {
                self->fault_->faulted = true;
                self->fault_->what = "CPU exception " + std::to_string(intno);
            }
            uc_emu_stop(self->uc_);
            return;
        }
        if (self->on_svc) self->on_svc();
    }

    static void hook_block(uc_engine* uc, uint64_t addr, uint32_t size, void*) {
        uint32_t cpsr = 0;
        uc_reg_read(uc, UC_ARM_REG_CPSR, &cpsr);
        constexpr uint32_t kThumbBit = 1u << 5;
        coverage::record_block(static_cast<uint32_t>(addr), size, (cpsr & kThumbBit) != 0);
    }

    static bool hook_invalid(uc_engine*, uc_mem_type, uint64_t addr, int, int64_t, void* user) {
        auto* self = static_cast<UnicornBackend*>(user);
        if (self->fault_) {
            self->fault_->faulted = true;
            self->fault_->addr = addr;
            self->fault_->what = "invalid memory access";
        }
        return false;
    }

    GuestMemory& mem_;
    uc_engine* uc_ = nullptr;
    uc_hook intr_hook_ = 0;
    uc_hook invalid_hook_ = 0;
    uc_hook block_hook_ = 0;
    CpuFault* fault_ = nullptr;
    bool stop_requested_ = false;
};

}  // namespace

std::unique_ptr<CpuBackend> make_unicorn_backend(GuestMemory& mem, std::string& error) {
    auto b = std::make_unique<UnicornBackend>(mem);
    if (!b->init(error)) return nullptr;
    return b;
}

}  // namespace pemu
