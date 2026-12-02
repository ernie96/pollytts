// Tests the AOT backend's host-side protection with hand-written "translated" functions instead of
// aotgen output: a guest access to unmapped memory must come back as a guest fault (Windows
// structured exception, or SIGSEGV/SIGBUS on POSIX systems) and the backend must run again
// afterwards; deep guest recursion must stop nesting host calls at the host stack floor and at
// the depth limit and still compute the right result.
//
// Builds with cpu_aot.cpp (no JIT fallback) and the emulator core; this file supplies the module
// list that aotgen output normally supplies. Prints "aot_runtime_test: ALL PASS" on success.
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <pthread.h>
#endif

#include "aot_rt.h"
#include "emu/aot_guard.h"
#include "emu/cpu_backend.h"
#include "emu/guest_memory.h"

namespace {

int failures = 0;

void check(bool ok, const std::string& what) {
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", what.c_str());
    if (!ok) ++failures;
}

// Guest layout: one page of "code" at kCode (its bytes only have to match the hash), a stack.
constexpr uint32_t kCode = 0x00010000;
constexpr uint32_t kStackLo = 0x00100000;
constexpr uint32_t kStackSize = 0x00400000;
constexpr uint32_t kUnmapped = 0x70000000;
constexpr uint32_t kCodeBytes = 32;
// Entry offsets in the fake library.
constexpr uint32_t kFault = 0, kSetAndStop = 4, kRec = 8, kRecRet = 12, kStop = 16;

uint32_t g_max_depth = 0;  // deepest aot_call nesting seen in rec
uintptr_t g_lowest = ~uintptr_t(0);  // lowest host stack address rec used

const AotBox* t_fault(AotCtx* c, uint32_t, uint32_t);
const AotBox* t_set_and_stop(AotCtx* c, uint32_t, uint32_t);
const AotBox* t_rec(AotCtx* c, uint32_t B, uint32_t entry);
const AotBox* t_stop(AotCtx* c, uint32_t, uint32_t);

const AotBox box_fault = {t_fault, 0, 1, 0, 0};
const AotBox box_set_and_stop = {t_set_and_stop, 0, 1, 0, 0};
const AotBox box_rec = {t_rec, 0, 1, 0, 0};
const AotBox box_rec_ret = {t_rec, 1, 1, 0, 0};
const AotBox box_stop = {t_stop, 0, 1, 0, 0};

void stop_here(AotCtx* c) { c->svc(c, 0); }  // the test's on_svc stops the backend

// Reads guest memory at r0 into r1.
const AotBox* t_fault(AotCtx* c, uint32_t, uint32_t) {
    c->r[1] = RD32(c->mem, c->r[0]);
    stop_here(c);
    return 0;
}

const AotBox* t_set_and_stop(AotCtx* c, uint32_t, uint32_t) {
    c->r[0] = 42;
    stop_here(c);
    return 0;
}

// int rec(int n) { return n == 0 ? 0 : rec(n - 1) + 1; } with the count in r1, in the shape
// write_c.cpp gives calls: registers in locals, a host call through aot_call that continues at
// the return block if the callee came back there, else leaves to the dispatcher. A large frame
// makes the host stack run short before AOT_MAX_DEPTH when the thread's stack is small.
const AotBox* t_rec(AotCtx* c, uint32_t B, uint32_t entry) {
    volatile char frame[6000];
    frame[0] = static_cast<char>(c->r[0]);
    if (c->depth > g_max_depth) g_max_depth = c->depth;
    if (reinterpret_cast<uintptr_t>(&frame[0]) < g_lowest) g_lowest = reinterpret_cast<uintptr_t>(&frame[0]);
    uint8_t* const M = c->mem;
    if (entry == 1) goto ret;
    if (c->r[0] == 0) {
        c->r[15] = c->r[14];  // return
        return 0;
    }
    c->r[13] -= 4;
    WR32(M, c->r[13], c->r[14]);
    c->r[0] -= 1;
    c->r[14] = B + kRecRet;
    c->r[15] = B + kRec;
    aot_call(c, &box_rec, B, B + kRecRet, 0);
    if (c->r[15] != B + kRecRet || c->upper != 0 || c->halt) return 0;
ret:
    c->r[14] = RD32(M, c->r[13]);
    c->r[13] += 4;
    c->r[1] += 1;
    c->r[15] = c->r[14];
    (void)frame[0];
    return 0;
}

const AotBox* t_stop(AotCtx* c, uint32_t, uint32_t) {
    stop_here(c);
    return 0;
}

const AotEntry kEntries[] = {
    {kFault, 0, &box_fault},   {kSetAndStop, 0, &box_set_and_stop}, {kRec, 0, &box_rec},
    {kRecRet, 0, &box_rec_ret}, {kStop, 0, &box_stop},
};

uint64_t fnv1a(const uint8_t* p, size_t n) {
    uint64_t h = 0xcbf29ce484222325ull;
    for (size_t i = 0; i < n; ++i) {
        h ^= p[i];
        h *= 0x100000001b3ull;
    }
    return h;
}

uint8_t g_code[kCodeBytes];
AotLib g_lib;
AotModule g_module;

}  // namespace

extern "C" const AotModule* const polly_aot_modules[] = {&g_module, nullptr};

namespace {

struct Machine {
    pemu::GuestMemory mem;
    std::unique_ptr<pemu::CpuBackend> cpu;

    bool init() {
        std::string err;
        if (!mem.ok()) return false;
        cpu = pemu::make_aot_backend(mem, err);
        if (!cpu) {
            std::printf("backend: %s\n", err.c_str());
            return false;
        }
        cpu->on_svc = [this] { cpu->stop(); };
        if (!mem.map_fixed(kCode, pemu::kPageSize, pemu::kProtRead | pemu::kProtExec)) return false;
        if (!mem.write(kCode, g_code, kCodeBytes)) return false;
        if (!mem.map_fixed(kStackLo, kStackSize, pemu::kProtRead | pemu::kProtWrite)) return false;
        cpu->on_exec_map(kCode, pemu::kPageSize, 0, "/test/libtest.so");
        cpu->set_reg(pemu::kCpsr, 0x10);
        return true;
    }

    bool run_at(uint32_t off, pemu::CpuFault& f) {
        cpu->set_reg(pemu::kPc, kCode + off);
        return cpu->run(f);
    }
};

void test_fault() {
    Machine m;
    check(m.init(), "set up guest memory and the aot backend");
    pemu::CpuFault f;
    m.cpu->set_reg(pemu::kR0, kUnmapped + 0x123);
    const bool ok = m.run_at(kFault, f);
    check(!ok && f.faulted, "read from unmapped guest memory is reported as a guest fault");
    check(f.addr == kUnmapped + 0x123, "fault address is the guest address (" + std::to_string(f.addr) + ")");
    check(f.what.find("unmapped") != std::string::npos, "fault text: " + f.what);
    // The backend must still work after the fault (guard re-armed, state not stuck halted).
    pemu::CpuFault f2;
    const bool ok2 = m.run_at(kSetAndStop, f2);
    check(ok2 && !f2.faulted && m.cpu->reg(pemu::kR0) == 42, "backend runs again after a fault");
    // And faults again.
    pemu::CpuFault f3;
    m.cpu->set_reg(pemu::kR0, kUnmapped);
    check(!m.run_at(kFault, f3) && f3.addr == kUnmapped, "second fault is caught too");
}

struct RecResult {
    bool ran = false;
    bool ok = false;
    uint32_t r1 = 0;
    uint32_t max_depth = 0;
    uintptr_t floor = 0;
    uintptr_t lowest = 0;
};

void rec_body(void* p) {
    auto* res = static_cast<RecResult*>(p);
    res->floor = pemu::host_stack_floor(256 * 1024);
    Machine m;
    if (!m.init()) return;
    constexpr uint32_t kN = 20000;
    g_max_depth = 0;
    g_lowest = ~uintptr_t(0);
    m.cpu->set_reg(pemu::kR0, kN);
    m.cpu->set_reg(pemu::kR1, 0);
    m.cpu->set_reg(pemu::kSp, kStackLo + kStackSize);
    m.cpu->set_reg(pemu::kLr, kCode + kStop);
    pemu::CpuFault f;
    res->ok = m.run_at(kRec, f) && m.cpu->reg(pemu::kR1) == kN;
    res->r1 = m.cpu->reg(pemu::kR1);
    res->max_depth = g_max_depth;
    res->lowest = g_lowest;
    res->ran = true;
}

// Runs rec_body on a thread with the given stack size.
RecResult run_rec_on_thread(size_t stack) {
    RecResult r;
#ifdef _WIN32
    HANDLE h = CreateThread(
        nullptr, stack,
        [](void* p) -> DWORD {
            rec_body(p);
            return 0;
        },
        &r, STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr);
    if (!h) return r;
    WaitForSingleObject(h, INFINITE);
    CloseHandle(h);
#else
    pthread_attr_t a;
    pthread_attr_init(&a);
    pthread_attr_setstacksize(&a, stack);
    pthread_t t;
    if (pthread_create(&t, &a, [](void* p) -> void* {
            rec_body(p);
            return nullptr;
        }, &r) == 0) {
        pthread_join(t, nullptr);
    }
    pthread_attr_destroy(&a);
#endif
    return r;
}

void test_recursion() {
    // 1 MiB stack: 256 KiB is kept in reserve, so about 128 levels of ~6 KB frames fit.
    RecResult small = run_rec_on_thread(1024 * 1024);
    check(small.floor != 0, "host_stack_floor is known on this host");
    check(small.ran && small.ok, "recursion 20000 deep on a 1 MiB thread gives the right result (r1=" +
                                     std::to_string(small.r1) + ")");
    check(small.max_depth > 8 && small.max_depth < AOT_MAX_DEPTH,
          "host stack floor stopped nesting before the depth limit (deepest " + std::to_string(small.max_depth) + ")");
    check(small.lowest >= small.floor - 16 * 1024,
          "nesting stayed within one frame of the floor (lowest frame at floor + " + std::to_string(static_cast<long long>(small.lowest - small.floor)) +
              " bytes)");
    // 64 MiB stack: the depth limit is what stops nesting.
    RecResult big = run_rec_on_thread(64 * 1024 * 1024);
    check(big.ran && big.ok, "recursion 20000 deep on a 64 MiB thread gives the right result");
    check(big.max_depth == AOT_MAX_DEPTH, "depth limit stopped nesting (deepest " + std::to_string(big.max_depth) + ")");
}

}  // namespace

int main() {
    for (uint32_t i = 0; i < kCodeBytes; ++i) g_code[i] = static_cast<uint8_t>(0xA0 + i);
    g_lib = AotLib{"/test/libtest.so", 0, kCodeBytes, fnv1a(g_code, kCodeBytes),
                   static_cast<uint32_t>(sizeof(kEntries) / sizeof(kEntries[0])), kEntries};
    g_module = AotModule{"test", 1, &g_lib};
    test_fault();
    test_recursion();
    if (failures) {
        std::printf("aot_runtime_test: %d FAILED\n", failures);
        return 1;
    }
    std::printf("aot_runtime_test: ALL PASS\n");
    return 0;
}
