#include "aot_profile.h"

#include <algorithm>
#include <cstdio>
#include <map>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <timeapi.h>
#pragma comment(lib, "winmm.lib")
#endif

namespace pemu {

AotProfiler::~AotProfiler() {
    stop_ = true;
    if (sampler_.joinable()) sampler_.join();
#ifdef _WIN32
    if (target_) CloseHandle(target_);
#endif
}

void AotProfiler::start_on_this_thread() {
#ifdef _WIN32
    if (target_) return;
    HANDLE h = nullptr;
    DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &h,
                    THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, 0);
    target_ = h;
    samples_.reserve(1 << 20);
    timeBeginPeriod(1);  // 1 ms sleeps, so samples come about every millisecond
    sampler_ = std::thread([this] { loop(); });
#endif
}

void AotProfiler::loop() {
#ifdef _WIN32
    while (!stop_) {
        Sleep(1);
        if (SuspendThread(target_) == static_cast<DWORD>(-1)) continue;
        CONTEXT ctx{};
        ctx.ContextFlags = CONTEXT_CONTROL;
        if (GetThreadContext(target_, &ctx) && samples_.size() < samples_.capacity()) samples_.push_back(ctx.Rip);
        ResumeThread(target_);
    }
#endif
}

void AotProfiler::write(const std::string& path, const AotModule* const* modules) {
    stop_ = true;
    if (sampler_.joinable()) sampler_.join();
    // Group function start -> description (first block's library and offset).
    std::map<uintptr_t, std::string> fns;
    for (const AotModule* const* m = modules; *m; ++m) {
        for (uint32_t li = 0; li < (*m)->lib_count; ++li) {
            const AotLib& lib = (*m)->libs[li];
            for (uint32_t i = 0; i < lib.count; ++i) {
                const uintptr_t f = reinterpret_cast<uintptr_t>(lib.entries[i].box->fn);
                if (fns.count(f)) continue;
                char b[64];
                std::snprintf(b, sizeof(b), "+0x%x", lib.entries[i].offset);
                fns[f] = lib.guest_path + std::string(b);
            }
        }
    }
    const uintptr_t lo = fns.empty() ? 0 : fns.begin()->first;
    const uintptr_t hi = fns.empty() ? 0 : fns.rbegin()->first + 0x100000;
    std::map<std::string, size_t> hist;
    std::map<std::string, std::map<uintptr_t, size_t>> offsets;  // function -> code offset -> samples
    size_t other = 0, in_exe = 0;
    std::map<std::string, size_t> outside;  // host module -> samples outside translated code
    std::map<std::string, size_t> outside_at;  // module+offset -> samples
#ifdef _WIN32
    const uintptr_t exe = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
#endif
    for (uintptr_t ip : samples_) {
        auto it = fns.upper_bound(ip);
        if (ip < lo || ip >= hi || it == fns.begin()) {
            ++other;
#ifdef _WIN32
            MEMORY_BASIC_INFORMATION mbi{};
            if (VirtualQuery(reinterpret_cast<void*>(ip), &mbi, sizeof(mbi))) {
                if (reinterpret_cast<uintptr_t>(mbi.AllocationBase) == exe) ++in_exe;
                char name[MAX_PATH] = "?";
                GetModuleFileNameA(static_cast<HMODULE>(mbi.AllocationBase), name, MAX_PATH);
                ++outside[name];
                ++outside_at[std::string(name) + "+" + std::to_string(ip - reinterpret_cast<uintptr_t>(mbi.AllocationBase))];
            }
#endif
            continue;
        }
        ++hist[std::prev(it)->second];
        ++offsets[std::prev(it)->second][ip - std::prev(it)->first];
    }
    std::FILE* f = std::fopen(path.c_str(), "a");
    if (!f) return;
    std::fprintf(f, "SAMPLES %zu\nOUTSIDE_TRANSLATED %zu (in the executable %zu)\n", samples_.size(), other, in_exe);
    for (const auto& [m, n] : outside) std::fprintf(f, "MODULE %zu %s\n", n, m.c_str());
    {
        std::vector<std::pair<size_t, std::string>> at;  // hottest host addresses (module+offset)
        for (const auto& [k, n] : outside_at) at.push_back({n, k});
        std::sort(at.rbegin(), at.rend());
        for (size_t i = 0; i < at.size() && i < 15; ++i) std::fprintf(f, "HOST %zu %s\n", at[i].first, at[i].second.c_str());
    }
    std::vector<std::pair<size_t, std::string>> v;
    for (const auto& [k, n] : hist) v.push_back({n, k});
    std::sort(v.rbegin(), v.rend());
    for (size_t i = 0; i < v.size() && i < 60; ++i) std::fprintf(f, "%zu %s\n", v[i].first, v[i].second.c_str());
    // Hottest code offsets (bytes from the C function's start) in the three hottest functions.
    for (size_t i = 0; i < v.size() && i < 3; ++i) {
        std::vector<std::pair<size_t, uintptr_t>> o;
        for (const auto& [off, n] : offsets[v[i].second]) o.push_back({n, off});
        std::sort(o.rbegin(), o.rend());
        std::fprintf(f, "HOT %s:", v[i].second.c_str());
        for (size_t k = 0; k < o.size() && k < 20; ++k) std::fprintf(f, " 0x%zx:%zu", static_cast<size_t>(o[k].second), o[k].first);
        std::fprintf(f, "\n");
    }
    std::fclose(f);
}

}  // namespace pemu
