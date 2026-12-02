// Contents of the Linux "kuser helpers" page (Documentation/arm/kernel_user_helpers.rst) that the
// emulator maps at 0xffff0000. Shared by process.cpp and aotgen, which translates the helpers like a
// library named kKuserPath (file offset = offset in the page).
#pragma once

#include <cstdint>
#include <cstring>
#include <vector>

namespace pemu::kuser {

constexpr uint32_t kAddr = 0xffff0000;
constexpr uint32_t kSize = 0x1000;
constexpr const char* kPath = "[kuser_helpers]";

// The emulator runs one guest thread at a time and never preempts mid-sequence, so the
// uniprocessor versions are atomic.
constexpr uint32_t kBarrier[] = {0xf57ff05b, 0xe12fff1e};                // dmb ish; bx lr
constexpr uint32_t kCmpxchg[] = {0xe5923000, 0xe0533000, 0x05821000,     // ldr r3,[r2]; subs r3,r3,r0; streq r1,[r2]
                                 0xe2730000, 0xe12fff1e};                // rsbs r0,r3,#0; bx lr
constexpr uint32_t kGetTls[] = {0xee1d0f70, 0xe12fff1e};                 // mrc p15,0,r0,c13,c0,3; bx lr
constexpr uint32_t kVersion = 2;

inline std::vector<uint8_t> page() {
    std::vector<uint8_t> p(kSize, 0);
    std::memcpy(p.data() + 0xfa0, kBarrier, sizeof(kBarrier));
    std::memcpy(p.data() + 0xfc0, kCmpxchg, sizeof(kCmpxchg));
    std::memcpy(p.data() + 0xfe0, kGetTls, sizeof(kGetTls));
    std::memcpy(p.data() + 0xffc, &kVersion, sizeof(kVersion));
    return p;
}

}  // namespace pemu::kuser
