// The Android build has no Unicorn backend and no ahead-of-time translated code (Android allows
// JIT, so Dynarmic is used); process.cpp still names both for PEMU_CPU=unicorn and PEMU_CPU=aot.
#include "emu/cpu_backend.h"

namespace pemu {

std::unique_ptr<CpuBackend> make_unicorn_backend(GuestMemory&, std::string& error) {
    error = "the Unicorn CPU backend is not part of the Android build";
    return nullptr;
}

std::unique_ptr<CpuBackend> make_aot_backend(GuestMemory&, std::string& error) {
    error = "the ahead-of-time CPU backend is not part of the Android build";
    return nullptr;
}

}  // namespace pemu
