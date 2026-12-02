// Host-side protection for running translated guest code (cpu_aot.cpp).
//
// Translated code reads and writes guest memory directly at host_base + address. An access to a
// guest page that is not mapped faults in the host: an access violation on Windows, SIGSEGV or
// SIGBUS on Linux, Android and Apple systems. run_with_fault_guard turns such a fault into a
// return value so the backend can report a guest crash instead of the host process dying.
//
// Translated guest calls nest as host calls, so the backend also needs the lowest address the
// host stack may grow to; host_stack_floor gives it for the calling thread.
#pragma once

#include <cstddef>
#include <cstdint>

namespace pemu {

struct GuardedFault {
    uintptr_t host_addr = 0;  // faulting host address
};

// Runs fn(arg). Returns true if it returned normally. Returns false if it faulted on a host
// address in [lo, lo + size), with the address in *fault; control comes back here as if fn had
// returned (host frames between are abandoned without running destructors, so fn must only run
// code that can be abandoned: translated code and the calls it makes into the emulator).
// Faults outside the range are passed on unchanged (on POSIX systems to the handler that was
// installed before, else the default action, which ends the process).
//
// POSIX: the first call installs SIGSEGV and SIGBUS handlers (sigaction, SA_ONSTACK) for the
// process, and each thread gets an alternate signal stack the first time it calls this.
bool run_with_fault_guard(void (*fn)(void*), void* arg, const void* lo, uint64_t size, GuardedFault* fault);

// Lowest host stack address of the calling thread plus `reserve` bytes, or 0 if unknown.
// Windows: GetCurrentThreadStackLimits. Apple: pthread_get_stackaddr_np and
// pthread_get_stacksize_np. Linux and Android: pthread_getattr_np.
uintptr_t host_stack_floor(size_t reserve);

}  // namespace pemu
