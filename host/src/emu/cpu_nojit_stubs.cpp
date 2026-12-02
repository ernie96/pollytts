// For builds without a JIT (polly_run_nojit, and iOS): only the aot backend exists.
#include "cpu_backend.h"

namespace pemu {

std::unique_ptr<CpuBackend> make_unicorn_backend(GuestMemory&, std::string& error) {
    error = "this build has no Unicorn backend; set PEMU_CPU=aot";
    return nullptr;
}

std::unique_ptr<CpuBackend> make_dynarmic_backend(GuestMemory&, std::string& error) {
    error = "this build has no Dynarmic backend; set PEMU_CPU=aot";
    return nullptr;
}

}  // namespace pemu
