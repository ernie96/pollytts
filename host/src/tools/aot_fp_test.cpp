// Checks the vector float helpers in aot_rt.h that have no plain C equivalent against Dynarmic's
// reference implementations of the ARM pseudocode, with the A32 Advanced SIMD standard FPSCR
// (flush to zero, default NaN, round to nearest): VRECPE.F32 (FPRecipEstimate), VRSQRTE.F32
// (FPRSqrtEstimate) and VCVT.S32/U32.F32 to fixed point (FPToFixed), for every rounding mode the
// IR can ask for. The estimates depend only on the sign, exponent and top 9 mantissa bits, so all
// of those are covered; the conversions use 2 million mixed inputs per fbits/rounding pair.
//
// Prints "aot_fp_test: ALL PASS" on success, else the first few mismatches and a count.
#include <cstdint>
#include <cstdio>
#include <vector>

#include "aot_rt.h"
#include "dynarmic/common/fp/fpcr.h"
#include "dynarmic/common/fp/fpsr.h"
#include "dynarmic/common/fp/op/FPRSqrtEstimate.h"
#include "dynarmic/common/fp/op/FPRecipEstimate.h"
#include "dynarmic/common/fp/op/FPToFixed.h"
#include "dynarmic/common/fp/rounding_mode.h"

namespace {

using Dynarmic::FP::FPCR;
using Dynarmic::FP::FPSR;
using Dynarmic::FP::RoundingMode;

long failures = 0;

void mismatch(const char* what, uint32_t in, uint32_t want, uint32_t got, int fbits = -1, int rm = -1) {
    if (++failures <= 10) {
        std::printf("FAIL %s(0x%08x", what, in);
        if (fbits >= 0) std::printf(", fbits %d, rounding %d", fbits, rm);
        std::printf("): Dynarmic 0x%08x, aot 0x%08x\n", want, got);
    }
}

FPCR standard_fpscr() {
    FPCR f;
    f.FZ(true);
    f.DN(true);
    return f;
}

// Every sign, exponent and top-9-bit mantissa, each with a varying low part.
std::vector<uint32_t> estimate_inputs() {
    std::vector<uint32_t> v;
    v.reserve(1u << 19);
    for (uint32_t hi = 0; hi < (1u << 18); ++hi) {
        const uint32_t top = hi << 14;
        v.push_back(top);
        v.push_back(top | ((hi * 2654435761u) & 0x3FFFu));
    }
    return v;
}

// Mixed inputs for conversions: specials, values around integer and saturation boundaries, and
// pseudo-random bit patterns.
std::vector<uint32_t> conversion_inputs() {
    std::vector<uint32_t> v = {0x00000000u, 0x80000000u, 0x00000001u, 0x807FFFFFu, 0x7F800000u, 0xFF800000u,
                               0x7FC00000u, 0x7F800001u, 0xFFC00001u, 0x4F000000u, 0x4EFFFFFFu, 0xCF000000u,
                               0xCF000001u, 0x4F800000u, 0x4F7FFFFFu, 0x3F000000u, 0xBF000000u, 0x3FC00000u,
                               0xBFC00000u, 0x40200000u, 0xC0200000u, 0x3EFFFFFFu, 0xBEFFFFFFu};
    uint64_t s = 0x9E3779B97F4A7C15ull;
    while (v.size() < 2000000) {
        s ^= s << 13;
        s ^= s >> 7;
        s ^= s << 17;
        uint32_t x = static_cast<uint32_t>(s);
        // Bias half the inputs toward exponents that convert to in-range integers.
        if (v.size() & 1) x = (x & 0x807FFFFFu) | ((100u + (x >> 24) % 60u) << 23);
        v.push_back(x);
    }
    return v;
}

void test_estimates() {
    const FPCR fpcr = standard_fpscr();
    long checked = 0;
    for (uint32_t x : estimate_inputs()) {
        FPSR fpsr;
        const uint32_t want_r = Dynarmic::FP::FPRecipEstimate<uint32_t>(x, fpcr, fpsr);
        const uint32_t got_r = aot_recpe32(x);
        if (want_r != got_r) mismatch("recpe", x, want_r, got_r);
        const uint32_t want_s = Dynarmic::FP::FPRSqrtEstimate<uint32_t>(x, fpcr, fpsr);
        const uint32_t got_s = aot_rsqrte32(x);
        if (want_s != got_s) mismatch("rsqrte", x, want_s, got_s);
        checked += 2;
    }
    std::printf("estimates: %ld values checked\n", checked);
}

void test_to_fixed() {
    const FPCR fpcr = standard_fpscr();
    const std::vector<uint32_t> in = conversion_inputs();
    const int fbits_list[] = {0, 1, 8, 16, 31, 32};
    long checked = 0;
    for (int fbits : fbits_list) {
        for (int rm = 0; rm <= 4; ++rm) {
            for (int is_unsigned = 0; is_unsigned <= 1; ++is_unsigned) {
                for (uint32_t x : in) {
                    FPSR fpsr;
                    const uint32_t want = static_cast<uint32_t>(Dynarmic::FP::FPToFixed<uint32_t>(
                        32, x, static_cast<size_t>(fbits), is_unsigned != 0, fpcr, static_cast<RoundingMode>(rm), fpsr));
                    const uint32_t got = aot_vtofix32(x, fbits, rm, 1, is_unsigned);
                    if (want != got) mismatch(is_unsigned ? "tofixu" : "tofixs", x, want, got, fbits, rm);
                    ++checked;
                }
            }
        }
    }
    std::printf("conversions: %ld values checked\n", checked);
}

}  // namespace

int main() {
    test_estimates();
    test_to_fixed();
    if (failures) {
        std::printf("aot_fp_test: %ld FAILED\n", failures);
        return 1;
    }
    std::printf("aot_fp_test: ALL PASS\n");
    return 0;
}
