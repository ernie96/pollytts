// Sampling profiler for translated code (Windows only; PEMU_AOT_PROFILE=<file>). A background thread
// samples the instruction pointer of the thread running guest code about once a millisecond and
// attributes each sample to a translated C function (by library and file offset of its first
// block) or to other host code.
#pragma once

#include <atomic>
#include <cstdint>
#include <string>
#include <thread>
#include <vector>

#include "../aot/aot_rt.h"

namespace pemu {

class AotProfiler {
public:
    AotProfiler() = default;
    ~AotProfiler();
    AotProfiler(const AotProfiler&) = delete;
    AotProfiler& operator=(const AotProfiler&) = delete;

    // Starts sampling the calling thread (once).
    void start_on_this_thread();
    // Writes the report; modules give the function boundaries.
    void write(const std::string& path, const AotModule* const* modules);

private:
    void loop();

    std::thread sampler_;
    std::atomic<bool> stop_{false};
#ifdef _WIN32
    void* target_ = nullptr;  // the sampled thread
#endif
    std::vector<uintptr_t> samples_;
};

}  // namespace pemu
