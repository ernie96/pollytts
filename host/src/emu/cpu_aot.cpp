// AOT backend: runs guest code that aotgen translated to C ahead of time (host/src/aot). Translated
// code is found by library path and file offset through the executable mappings, so it works
// wherever a library is loaded, and only if the loaded bytes match the translated ones.
//
// Two builds of this file:
//   POLLY_AOT_FALLBACK=1  code that was not translated runs on a Dynarmic JIT configured like the
//                         dynarmic backend (Windows diagnosis; every fallback entry is logged).
//   POLLY_AOT_FALLBACK=0  no JIT at all (what iOS needs): reaching code that was not translated
//                         stops the guest with an error naming the library and file offset.
//
// PEMU_AOT_LOG=<file> appends a report when the backend ends: guest instructions run translated
// and on the fallback, and every untranslated entry point by library and file offset.
#include <algorithm>
#include <atomic>
#include <cfenv>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#ifndef POLLY_AOT_FALLBACK
#define POLLY_AOT_FALLBACK 1
#endif

#if POLLY_AOT_FALLBACK
#include <dynarmic/interface/A32/a32.h>
#include <dynarmic/interface/A32/config.h>
#include <dynarmic/interface/A32/coprocessor.h>
#include <dynarmic/interface/exclusive_monitor.h>
#endif

#include "../aot/aot_rt.h"
#include "aot_guard.h"
#include "aot_profile.h"
#include "cpu_backend.h"
#include "guest_memory.h"

// Null-terminated list of generated modules (aot_registry.c, written by CMake).
extern "C" const AotModule* const polly_aot_modules[];

namespace pemu {

namespace {

// Dynarmic::A32::Exception values, which the translated code passes to ctx.exception.
enum AotException : uint32_t {
    kUndefinedInstruction = 0, kUnpredictableInstruction, kDecodeError, kSendEvent, kSendEventLocal,
    kWaitForInterrupt, kWaitForEvent, kYield, kBreakpoint, kPreloadData, kPreloadDataWithIntentToWrite,
    kPreloadInstruction, kNoExecuteFault,
};

uint64_t fnv1a(const uint8_t* p, size_t n) {
    uint64_t h = 0xcbf29ce484222325ull;
    for (size_t i = 0; i < n; ++i) {
        h ^= p[i];
        h *= 0x100000001b3ull;
    }
    return h;
}

struct ExecMap {
    uint32_t addr;
    uint32_t len;
    uint64_t offset;
    std::string path;
    std::vector<const AotLib*> libs;  // translated code for this mapping; empty once dropped
};

// A translated block found for a guest location (copied into the dispatch cache, so the dispatcher
// does not read the AotBox itself: boxes are spread over the whole module, reading one is often a
// cache miss).
struct Target {
    AotBox box;
    uint32_t base;  // B: guest address of file offset 0
};

#if POLLY_AOT_FALLBACK
constexpr uint32_t kFpscrModeMask = 0x07F70000;

using Dynarmic::A32::CoprocReg;
using Dynarmic::A32::Coprocessor;

uint64_t cp15_nop(void*, uint32_t, uint32_t) { return 0; }

// CP15 for the fallback JIT; same behaviour as cpu_dynarmic.cpp, with the thread registers in the
// AOT context so translated code and the JIT see the same values.
class Cp15 final : public Coprocessor {
public:
    explicit Cp15(AotCtx& ctx) : ctx_(ctx) {}
    std::optional<Callback> CompileInternalOperation(bool, unsigned, CoprocReg, CoprocReg, CoprocReg,
                                                     unsigned) override {
        return std::nullopt;
    }
    CallbackOrAccessOneWord CompileSendOneWord(bool two, unsigned opc1, CoprocReg crn, CoprocReg crm,
                                               unsigned opc2) override {
        if (two || opc1 != 0) return std::monostate{};
        if (crn == CoprocReg::C7 && (crm == CoprocReg::C5 || crm == CoprocReg::C10)) {
            return Callback{&cp15_nop, std::nullopt};
        }
        if (crn == CoprocReg::C13 && crm == CoprocReg::C0 && opc2 == 2) return &ctx_.tpidrurw;
        return std::monostate{};
    }
    CallbackOrAccessTwoWords CompileSendTwoWords(bool, unsigned, CoprocReg) override { return std::monostate{}; }
    CallbackOrAccessOneWord CompileGetOneWord(bool two, unsigned opc1, CoprocReg crn, CoprocReg crm,
                                              unsigned opc2) override {
        if (two || opc1 != 0 || crn != CoprocReg::C13 || crm != CoprocReg::C0) return std::monostate{};
        if (opc2 == 3) return &ctx_.tpidruro;
        if (opc2 == 2) return &ctx_.tpidrurw;
        return std::monostate{};
    }
    CallbackOrAccessTwoWords CompileGetTwoWords(bool, unsigned, CoprocReg) override { return std::monostate{}; }
    std::optional<Callback> CompileLoadWords(bool, bool, CoprocReg, std::optional<uint8_t>) override {
        return std::nullopt;
    }
    std::optional<Callback> CompileStoreWords(bool, bool, CoprocReg, std::optional<uint8_t>) override {
        return std::nullopt;
    }

private:
    AotCtx& ctx_;
};
#define AOT_BACKEND_BASES public CpuBackend, public MemoryObserver, public Dynarmic::A32::UserCallbacks
#else
#define AOT_BACKEND_BASES public CpuBackend, public MemoryObserver
#endif

class AotBackend final : AOT_BACKEND_BASES {
public:
    explicit AotBackend(GuestMemory& mem) : mem_(mem) {
        std::memset(&ctx_, 0, sizeof(ctx_));
        ctx_.exclusive_addr = AOT_NO_EXCLUSIVE;
    }

    ~AotBackend() override {
        mem_.set_observer(nullptr);
        write_report();
        if (const char* p = std::getenv("PEMU_AOT_PROFILE"); p && *p && profiler_) profiler_->write(p, polly_aot_modules);
    }

    bool init(std::string& error) {
        if (!mem_.ok()) {
            error = "guest memory reservation failed";
            return false;
        }
        ctx_.mem = mem_.host_base();
        ctx_.host = this;
        ctx_.svc = [](AotCtx* c, uint32_t) { static_cast<AotBackend*>(c->host)->call_svc(); };
        ctx_.exception = [](AotCtx* c, uint32_t pc, uint32_t e) { static_cast<AotBackend*>(c->host)->exception(pc, e); };
        ctx_.resolve = [](AotCtx* c, uint32_t* base) { return static_cast<AotBackend*>(c->host)->resolve(base); };
        ctx_.dcache = cache_.data();
#if POLLY_AOT_FALLBACK
        if (!init_jit()) return false;
        ctx_.box_mask = AOT_BOX_EXCLUSIVE;  // LDREX/STREX code stays on the JIT, see aot_rt.h
#endif
        mem_.set_observer(this);
        size_t libs = 0;
        for (const AotModule* const* m = polly_aot_modules; *m; ++m) libs += (*m)->lib_count;
        if (libs == 0) std::fprintf(stderr, "pemu: aot backend has no translated code\n");
        return true;
    }

    const char* name() const override { return "aot"; }

    uint32_t reg(int r) const override {
#if POLLY_AOT_FALLBACK
        if (in_jit_) {
            if (r >= 0 && r < 16) return jit_->Regs()[static_cast<size_t>(r)];
            if (r == kCpsr) return jit_->Cpsr();
        }
#endif
        if (r >= 0 && r < 16) return ctx_.r[r];
        if (r == kCpsr) return full_cpsr();
        if (r == kTls) return ctx_.tpidruro;
        return 0;
    }
    void set_reg(int r, uint32_t v) override {
#if POLLY_AOT_FALLBACK
        if (in_jit_) {
            if (r >= 0 && r < 16) jit_->Regs()[static_cast<size_t>(r)] = v;
            if (r == kCpsr) jit_->SetCpsr(v);
            if (r == kTls) ctx_.tpidruro = v;
            return;
        }
#endif
        if (r >= 0 && r < 16) ctx_.r[r] = v;
        if (r == kCpsr) set_full_cpsr(v);
        if (r == kTls) ctx_.tpidruro = v;
    }

    void save(CpuContext& c) override {
        std::memcpy(c.regs.data(), ctx_.r, sizeof(ctx_.r));
        std::memcpy(c.ext.data(), ctx_.ext, sizeof(ctx_.ext));
        c.cpsr = full_cpsr();
        c.fpscr = GETFPSCR(&ctx_);
        c.tls = ctx_.tpidruro;
    }
    void load(const CpuContext& c) override {
        std::memcpy(ctx_.r, c.regs.data(), sizeof(ctx_.r));
        std::memcpy(ctx_.ext, c.ext.data(), sizeof(ctx_.ext));
        set_full_cpsr(c.cpsr);
        SETFPSCR(&ctx_, c.fpscr);
        ctx_.tpidruro = c.tls;
        ctx_.exclusive_state = 0;
#if POLLY_AOT_FALLBACK
        jit_->ClearExclusiveState();
#endif
    }

    bool run(CpuFault& fault) override {
        fault_ = &fault;
        ctx_.stack_floor = stack_floor();
        if (const char* p = std::getenv("PEMU_AOT_PROFILE"); p && *p && !profiler_) {
            profiler_ = std::make_unique<AotProfiler>();
            profiler_->start_on_this_thread();
        }
        std::feclearexcept(FE_ALL_EXCEPT);  // guest flags start from ctx_.fpsr_exc
        uint32_t fault_addr = 0;
        if (!run_guarded(&fault_addr)) {
            fail(fault_addr, "translated code accessed unmapped guest memory (last block at " +
                                 describe(static_cast<uint32_t>(last_location_)) + ")");
        }
        fold_fp_flags();
        halt_.store(false);
        ctx_.halt = 0;
#if POLLY_AOT_FALLBACK
        jit_->ClearHalt(Dynarmic::HaltReason::UserDefined1);
#endif
        fault_ = nullptr;
        return !fault.faulted;
    }

    void stop() override {
        halt_.store(true);
        ctx_.halt = 1;
#if POLLY_AOT_FALLBACK
        jit_->HaltExecution(Dynarmic::HaltReason::UserDefined1);
#endif
    }
    void invalidate_code(uint32_t addr, uint32_t len) override {
#if POLLY_AOT_FALLBACK
        jit_->InvalidateCacheRange(addr, len);
#else
        (void)addr;
        (void)len;
#endif
    }

    void on_exec_map(uint32_t addr, uint32_t len, uint64_t offset, const std::string& path) override {
        ExecMap m{addr, len, offset, path, {}};
        const uint32_t base = static_cast<uint32_t>(addr - offset);
        for (const AotModule* const* mod = polly_aot_modules; *mod; ++mod) {
            for (uint32_t li = 0; li < (*mod)->lib_count; ++li) {
                const AotLib& lib = (*mod)->libs[li];
                if (path != lib.guest_path) continue;
                if (lib.hash_offset < offset || uint64_t(lib.hash_offset) + lib.hash_length > offset + len) {
                    std::fprintf(stderr, "pemu: aot: %s mapped without all translated code; not used\n", path.c_str());
                    continue;
                }
                const uint8_t* p = mem_.host_ptr(base + lib.hash_offset, lib.hash_length);
                if (!p || fnv1a(p, lib.hash_length) != lib.hash) {
                    std::fprintf(stderr, "pemu: aot: %s differs from the translated copy; not used\n", path.c_str());
                    continue;
                }
                // Entries are looked up in the library's sorted table when first reached (lookup()),
                // so registering a library costs nothing per entry.
                m.libs.push_back(&lib);
                clear_cache();
            }
        }
        maps_.push_back(std::move(m));
    }

    // MemoryObserver: drop translations when their code is unmapped or replaced.
    void on_map(uint32_t addr, uint32_t len, int, uint8_t* host) override {
#if POLLY_AOT_FALLBACK
        for (uint32_t off = 0; off < len; off += kPageSize) (*page_table_)[(addr + off) >> kPageShift] = host + off;
        if (jit_) jit_->InvalidateCacheRange(addr, len);
#else
        (void)host;
#endif
        drop_translations(addr, len);
    }
    void on_unmap(uint32_t addr, uint32_t len) override {
#if POLLY_AOT_FALLBACK
        for (uint32_t off = 0; off < len; off += kPageSize) (*page_table_)[(addr + off) >> kPageShift] = nullptr;
        if (jit_) jit_->InvalidateCacheRange(addr, len);
#endif
        drop_translations(addr, len);
    }
    void on_protect(uint32_t addr, uint32_t len, int prot) override {
#if POLLY_AOT_FALLBACK
        if (jit_ && (prot & kProtExec)) jit_->InvalidateCacheRange(addr, len);
#else
        (void)addr;
        (void)len;
        (void)prot;
#endif
    }

#if POLLY_AOT_FALLBACK
    // Dynarmic UserCallbacks (fallback JIT). Same behaviour as the dynarmic backend.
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
    void ExceptionRaised(uint32_t pc, Dynarmic::A32::Exception e) override { exception(pc, static_cast<uint32_t>(e)); }
    void AddTicks(uint64_t ticks) override { fallback_insns_ += ticks; }
    uint64_t GetTicksRemaining() override { return 1; }
#endif

private:
    // ---- running translated code

    uint64_t location() const { return (uint64_t(ctx_.upper) << 32) | ctx_.r[15]; }

    // Translated guest calls nest as host calls (aot_call); keep this much host stack in reserve.
    static uintptr_t stack_floor() { return host_stack_floor(256 * 1024); }

    // The top-level dispatcher; nested calls run through aot_call (aot_rt.h). Returns false if the
    // translated code touched unmapped guest memory (see aot_guard.h).
    bool run_guarded(uint32_t* fault_addr) {
        GuardedFault f;
        const bool ok = run_with_fault_guard([](void* self) { static_cast<AotBackend*>(self)->dispatch(); }, this,
                                             mem_.host_base(), uint64_t(1) << 32, &f);
        if (!ok) *fault_addr = static_cast<uint32_t>(f.host_addr - reinterpret_cast<uintptr_t>(mem_.host_base()));
        return ok;
    }

    void dispatch() {
        ctx_.depth = 0;
        while (!ctx_.halt) {
            uint32_t base = 0;
            const AotBox* box = resolve(&base);
            while (box && !ctx_.halt) {
                if (box->flags & ctx_.box_mask) break;
                box = box->fn(&ctx_, base, box->entry);
            }
        }
    }

    // Translated block for the current location, or the fallback / a stop if there is none.
    const AotBox* resolve(uint32_t* base) {
        for (;;) {
            if (ctx_.halt) return nullptr;
            const uint64_t loc = location();
            const uint64_t prev = last_location_;
            last_location_ = loc;
            const AotDispatchSlot* t = lookup(loc);
            if (t && !(t->flags & ctx_.box_mask)) {
                *base = t->base;
                ++dispatches_;
                resolved_ = AotBox{t->fn, t->entry, 0, 0, t->flags};
                return &resolved_;  // valid until the next resolve; callers read it at once
            }
            if (!t) {  // translated but kept on the JIT (LDREX/STREX) is not a miss
                if (!misses_.count(loc)) miss_from_[loc] = prev;
                ++misses_[loc];
            }
#if POLLY_AOT_FALLBACK
            run_fallback();
#else
            fail(static_cast<uint32_t>(loc), "no translated code for " + describe(static_cast<uint32_t>(loc)) +
                                                 ((loc >> 32) & 1 ? " (Thumb)" : " (ARM)"));
            return nullptr;
#endif
        }
    }

    // Direct-mapped cache in front of the libraries' sorted entry tables; aot_call reads it too
    // (AotDispatchSlot, aot_rt.h).
    static constexpr size_t kCacheSize = size_t(1) << AOT_DCACHE_BITS;
    const AotDispatchSlot* lookup(uint64_t key) {
        AotDispatchSlot& slot = cache_[aot_dcache_index(key)];
        if (slot.key == key) return &slot;
        ++cache_misses_;
        const std::optional<Target> t = find_entry(key);
        if (!t) return nullptr;
        slot.key = key;
        slot.fn = t->box.fn;
        slot.entry = t->box.entry;
        slot.flags = t->box.flags;
        slot.base = t->base;
        return &slot;
    }
    // Binary search in the translated mappings that hold the address, newest first. A mapping that
    // replaced or unmapped translated code has already dropped it (drop_translations), so this finds
    // the same entries a table filled at registration would.
    std::optional<Target> find_entry(uint64_t key) const {
        const uint32_t pc = static_cast<uint32_t>(key);
        const uint32_t upper = static_cast<uint32_t>(key >> 32);
        for (auto m = maps_.rbegin(); m != maps_.rend(); ++m) {
            if (pc < m->addr || pc - m->addr >= m->len) continue;
            const uint32_t base = static_cast<uint32_t>(m->addr - m->offset);
            const uint32_t off = pc - base;
            for (const AotLib* lib : m->libs) {
                const AotEntry* end = lib->entries + lib->count;
                const AotEntry* e = std::lower_bound(lib->entries, end, std::make_pair(off, upper),
                                                     [](const AotEntry& a, const std::pair<uint32_t, uint32_t>& k) {
                                                         return a.offset != k.first ? a.offset < k.first : a.upper < k.second;
                                                     });
                if (e != end && e->offset == off && e->upper == upper) return Target{*e->box, base};
            }
        }
        return std::nullopt;
    }
    void clear_cache() {
        for (auto& s : cache_) s.key = kNoKey;
    }

    // Only the replaced range loses its translations: a dynamic linker maps a library's whole span
    // first and then maps its data segments over part of it, and the code must stay translated. A
    // mapping that overlaps the range is cut into the parts before and after it.
    void drop_translations(uint32_t addr, uint32_t len) {
        const uint64_t end = uint64_t(addr) + len;
        bool any = false;
        std::vector<ExecMap> out;
        out.reserve(maps_.size() + 2);
        for (auto& m : maps_) {
            const uint64_t m_end = uint64_t(m.addr) + m.len;
            if (m.libs.empty() || m.addr >= end || m_end <= addr) {
                out.push_back(std::move(m));
                continue;
            }
            any = true;
            if (m.addr < addr) {
                ExecMap before = m;
                before.len = addr - m.addr;
                out.push_back(std::move(before));
            }
            ExecMap gone = m;  // kept for describe(), without translations
            gone.libs.clear();
            const uint32_t gone_lo = std::max<uint32_t>(m.addr, addr);
            gone.offset = m.offset + (gone_lo - m.addr);
            gone.addr = gone_lo;
            gone.len = static_cast<uint32_t>(std::min<uint64_t>(m_end, end) - gone_lo);
            out.push_back(gone);
            if (m_end > end) {
                ExecMap after = std::move(m);
                after.offset += static_cast<uint32_t>(end) - after.addr;
                after.addr = static_cast<uint32_t>(end);
                after.len = static_cast<uint32_t>(m_end - end);
                out.push_back(std::move(after));
            }
        }
        maps_ = std::move(out);
        if (any) clear_cache();
    }

    // ---- leaving guest code

    // Host code (system calls, the TensorFlow Lite bridge) may change the host's floating-point
    // flags; keep the guest's in ctx_.fpsr_exc meanwhile, as Dynarmic keeps its guest MXCSR.
    void fold_fp_flags() {
        ctx_.fpsr_exc |= HOSTFPFLAGS();
        std::feclearexcept(FE_ALL_EXCEPT);
    }

    void call_svc() {
        fold_fp_flags();
        if (on_svc) on_svc();
        std::feclearexcept(FE_ALL_EXCEPT);
    }

    void exception(uint32_t pc, uint32_t e) {
        switch (e) {
            case kSendEvent:
            case kSendEventLocal:
            case kWaitForInterrupt:
            case kWaitForEvent:
            case kYield:
            case kPreloadData:
            case kPreloadDataWithIntentToWrite:
            case kPreloadInstruction:
                return;  // hints: nothing to do on one emulated core
            default:
                fail(pc, "CPU exception " + std::to_string(e));
        }
    }

    void fail(uint32_t addr, std::string what) {
        if (fault_ && !fault_->faulted) {
            fault_->faulted = true;
            fault_->addr = addr;
            fault_->what = std::move(what);
        }
        stop();
    }

    uint32_t full_cpsr() const {
        return GETCPSR(&ctx_) | (ctx_.upper & 0xFC00u) | ((ctx_.upper & 0x0300u) << 17);
    }
    // Same as Dynarmic's A32JitState::SetCpsr (IT state included).
    void set_full_cpsr(uint32_t v) {
        SETCPSR(&ctx_, v);
        ctx_.upper |= (v & 0xFC00u) | ((v >> 17) & 0x0300u);
    }

#if POLLY_AOT_FALLBACK
    bool init_jit() {
        page_table_ = std::make_unique<std::array<uint8_t*, Dynarmic::A32::UserConfig::NUM_PAGE_TABLE_ENTRIES>>();
        page_table_->fill(nullptr);
        cp15_ = std::make_shared<Cp15>(ctx_);
        Dynarmic::A32::UserConfig cfg;
        cfg.callbacks = this;
        cfg.processor_id = 0;
        cfg.global_monitor = &monitor_;
        cfg.arch_version = Dynarmic::A32::ArchVersion::v7;
        cfg.page_table = page_table_.get();
        cfg.fastmem_pointer = reinterpret_cast<uintptr_t>(mem_.host_base());
        cfg.recompile_on_fastmem_failure = true;
        cfg.coprocessors[15] = cp15_;
        // Ticks bound each fallback run to one block, so control returns to translated code soon.
        cfg.enable_cycle_counting = true;
        cfg.define_unpredictable_behaviour = true;
        jit_ = std::make_unique<Dynarmic::A32::Jit>(cfg);
        jit_->SetFpscr(0);
        return true;
    }

    void to_jit() {
        fold_fp_flags();
        std::memcpy(jit_->Regs().data(), ctx_.r, sizeof(ctx_.r));
        std::memcpy(jit_->ExtRegs().data(), ctx_.ext, sizeof(ctx_.ext));
        jit_->SetCpsr(full_cpsr());
        jit_->SetFpscr(GETFPSCR(&ctx_));
    }
    void from_jit() {
        std::memcpy(ctx_.r, jit_->Regs().data(), sizeof(ctx_.r));
        std::memcpy(ctx_.ext, jit_->ExtRegs().data(), sizeof(ctx_.ext));
        set_full_cpsr(jit_->Cpsr());
        SETFPSCR(&ctx_, jit_->Fpscr());
    }
    uint64_t jit_location() const {
        const uint32_t cpsr = jit_->Cpsr();
        uint32_t upper = ((cpsr >> 5) & 1) | (((cpsr >> 9) & 1) << 1);
        upper |= (cpsr & 0xFC00u) | ((cpsr >> 17) & 0x0300u);
        upper |= jit_->Fpscr() & kFpscrModeMask;
        return (uint64_t(upper) << 32) | jit_->Regs()[15];
    }

    // Runs untranslated code on the JIT one block at a time until it reaches translated code.
    void run_fallback() {
        to_jit();
        in_jit_ = true;
        for (;;) {
            const Dynarmic::HaltReason hr = jit_->Run();
            if (static_cast<uint32_t>(hr) & static_cast<uint32_t>(Dynarmic::HaltReason::UserDefined1)) break;
            if (halt_.load(std::memory_order_relaxed)) break;
            const uint64_t loc = jit_location();
            const AotDispatchSlot* t = lookup(loc);
            if (t && !(t->flags & ctx_.box_mask)) break;
            if (!t) ++misses_[loc];
        }
        in_jit_ = false;
        from_jit();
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
#endif

    // ---- reporting

    // Library and file offset for a guest address, from the newest mapping that contains it.
    std::string describe(uint32_t pc) const {
        for (auto it = maps_.rbegin(); it != maps_.rend(); ++it) {
            if (pc >= it->addr && pc - it->addr < it->len) {
                char b[32];
                std::snprintf(b, sizeof(b), "+0x%llx", static_cast<unsigned long long>(it->offset + (pc - it->addr)));
                return it->path + b;
            }
        }
        char b[32];
        std::snprintf(b, sizeof(b), "0x%08x", pc);
        return b;
    }

    void write_report() {
        const char* path = std::getenv("PEMU_AOT_LOG");
        if (!path || !*path) return;
        std::FILE* f = std::fopen(path, "a");
        if (!f) return;
        std::fprintf(f, "BACKEND %s\nTRANSLATED_INSNS %llu\nFALLBACK_INSNS %llu\nMISSED_LOCATIONS %zu\n",
                     POLLY_AOT_FALLBACK ? "aot+dynarmic" : "aot-only",
                     static_cast<unsigned long long>(ctx_.insns), static_cast<unsigned long long>(fallback_insns_),
                     misses_.size());
        std::fprintf(f, "RESOLVE_CALLS %llu\nCACHE_MISSES %llu\n", static_cast<unsigned long long>(dispatches_),
                     static_cast<unsigned long long>(cache_misses_));
        std::vector<std::pair<uint64_t, uint64_t>> v(misses_.begin(), misses_.end());
        std::sort(v.begin(), v.end(), [](const auto& a, const auto& b) { return a.second > b.second; });
        for (const auto& [loc, n] : v) {
            std::string from;
            if (auto it = miss_from_.find(loc); it != miss_from_.end()) {
                from = " from " + describe(static_cast<uint32_t>(it->second));
            }
            std::fprintf(f, "MISS %llu %s upper=0x%x%s\n", static_cast<unsigned long long>(n),
                         describe(static_cast<uint32_t>(loc)).c_str(), static_cast<uint32_t>(loc >> 32), from.c_str());
        }
        std::fclose(f);
    }

    GuestMemory& mem_;
    AotCtx ctx_;
    static constexpr uint64_t kNoKey = ~uint64_t(0);  // never a location: upper has no bit 31
    std::vector<AotDispatchSlot> cache_ = std::vector<AotDispatchSlot>(kCacheSize, AotDispatchSlot{kNoKey, nullptr, 0, 0, 0, 0});
    AotBox resolved_{};  // what resolve() last returned
    std::vector<ExecMap> maps_;
    std::unordered_map<uint64_t, uint64_t> misses_;
    std::unordered_map<uint64_t, uint64_t> miss_from_;  // first miss -> previous dispatch location
    std::atomic<bool> halt_{false};
    uint64_t last_location_ = 0;
    uint64_t fallback_insns_ = 0;
    uint64_t dispatches_ = 0;     // blocks found through resolve() (aot_call's own cache hits not counted)
    uint64_t cache_misses_ = 0;   // lookups that missed the cache
    CpuFault* fault_ = nullptr;
    std::unique_ptr<AotProfiler> profiler_;
#if POLLY_AOT_FALLBACK
    std::unique_ptr<std::array<uint8_t*, Dynarmic::A32::UserConfig::NUM_PAGE_TABLE_ENTRIES>> page_table_;
    Dynarmic::ExclusiveMonitor monitor_{1};
    std::shared_ptr<Cp15> cp15_;
    std::unique_ptr<Dynarmic::A32::Jit> jit_;
    bool in_jit_ = false;
#endif
};

}  // namespace

std::unique_ptr<CpuBackend> make_aot_backend(GuestMemory& mem, std::string& error) {
    auto b = std::make_unique<AotBackend>(mem);
    if (!b->init(error)) return nullptr;
    return b;
}

}  // namespace pemu
