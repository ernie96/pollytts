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
#include "dynarmic/common/fp/op/FPRecipStepFused.h"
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

// VRECPS.F32 (standard FPSCR) against FPRecipStepFused, over the same inputs as the estimates
// paired with a second operand drawn from them.
void test_recip_step() {
    const FPCR fpcr = standard_fpscr();
    const std::vector<uint32_t> in = estimate_inputs();
    long checked = 0;
    for (size_t i = 0; i < in.size(); ++i) {
        const uint32_t a = in[i];
        const uint32_t b = in[(i * 7919u + 104729u) % in.size()];
        FPSR fpsr;
        const uint32_t want = Dynarmic::FP::FPRecipStepFused<uint32_t>(a, b, fpcr, fpsr);
        const uint32_t got = aot_recps32(a, b);
        if (want != got) mismatch("recps", a, want, got, static_cast<int>(b & 0x7FFFFFFF), 0);
        ++checked;
    }
    std::printf("recip step: %ld values checked\n", checked);
}

// The ARM pseudocode for the integer ops, exact in 64 bits for 8- and 16-bit lanes.
int64_t saturate(int64_t v, int64_t lo, int64_t hi, bool& sat) {
    if (v < lo) { sat = true; return lo; }
    if (v > hi) { sat = true; return hi; }
    return v;
}
int64_t shifted_exact(int64_t e, int s) {  // e * 2^s, or floor(e / 2^-s); |e| < 2^16
    if (s >= 0) return s >= 40 ? (e > 0 ? (int64_t)1 << 60 : e < 0 ? -((int64_t)1 << 60) : 0) : e * ((int64_t)1 << s);
    return -s >= 40 ? (e < 0 ? -1 : 0) : (e >> -s);
}

template<int BITS>
void test_int_ops() {
    const int64_t smin = -((int64_t)1 << (BITS - 1)), smax = ((int64_t)1 << (BITS - 1)) - 1, umax = ((int64_t)1 << BITS) - 1;
    const uint64_t mask = (uint64_t)umax;
    auto lanes = [&](uint64_t v) {  // the value in every lane
        uint64_t r = 0;
        for (int i = 0; i < 64; i += BITS) r |= (v & mask) << i;
        return VMAKE(r, r);
    };
    auto lane0 = [&](V128 v) { return (uint64_t)(v.lo & mask); };
    long checked = 0;
    for (int64_t raw = 0; raw <= umax; ++raw) {
        const int64_t se = raw > smax ? raw - (umax + 1) : raw;  // signed view
        const int64_t ue = raw;                                   // unsigned view
        const V128 a = lanes((uint64_t)raw);
        for (int sb = 0; sb < 256; ++sb) {
            const int s = (int8_t)sb;
            const V128 b = lanes((uint64_t)sb | (BITS > 8 ? 0xA500u : 0u));
            // VRSHL: (e + round) >> -s for right shifts, e << s (truncated) for left shifts.
            int64_t rs, ru;
            if (s >= 0) {
                rs = shifted_exact(se, s);
                ru = shifted_exact(ue, s);
            } else {
                const int k = -s;
                rs = k > 40 ? 0 : (se + ((int64_t)1 << (k - 1))) >> k;
                ru = k > 40 ? 0 : (ue + ((int64_t)1 << (k - 1))) >> k;
            }
            uint32_t qc = 0;
            const uint64_t got_rs = BITS == 8 ? lane0(VRSHLS8(a, b)) : lane0(VRSHLS16(a, b));
            const uint64_t got_ru = BITS == 8 ? lane0(VRSHLU8(a, b)) : lane0(VRSHLU16(a, b));
            if (got_rs != ((uint64_t)rs & mask)) mismatch("vrshl.s", (uint32_t)raw, (uint32_t)((uint64_t)rs & mask), (uint32_t)got_rs, sb, BITS);
            if (got_ru != ((uint64_t)ru & mask)) mismatch("vrshl.u", (uint32_t)raw, (uint32_t)((uint64_t)ru & mask), (uint32_t)got_ru, sb, BITS);
            // VQSHL by register: saturated, no rounding.
            bool sat_s = false, sat_u = false;
            const int64_t qs = saturate(shifted_exact(se, s), smin, smax, sat_s);
            const int64_t qu = saturate(shifted_exact(ue, s), 0, umax, sat_u);
            qc = 0;
            const uint64_t got_qs = BITS == 8 ? lane0(VSQSHL8(a, b, &qc)) : lane0(VSQSHL16(a, b, &qc));
            if (got_qs != ((uint64_t)qs & mask) || (qc != 0) != sat_s) mismatch("vqshl.s", (uint32_t)raw, (uint32_t)((uint64_t)qs & mask), (uint32_t)got_qs, sb, BITS);
            qc = 0;
            const uint64_t got_qu = BITS == 8 ? lane0(VUQSHL8(a, b, &qc)) : lane0(VUQSHL16(a, b, &qc));
            if (got_qu != ((uint64_t)qu & mask) || (qc != 0) != sat_u) mismatch("vqshl.u", (uint32_t)raw, (uint32_t)((uint64_t)qu & mask), (uint32_t)got_qu, sb, BITS);
            checked += 4;
        }
        // VQSHLU by immediate.
        for (int s = 0; s < BITS; ++s) {
            bool sat = false;
            const int64_t want = saturate(shifted_exact(se, s), 0, umax, sat);
            uint32_t qc = 0;
            const uint64_t got = BITS == 8 ? lane0(VSQSHLU8(a, (uint8_t)s, &qc)) : lane0(VSQSHLU16(a, (uint8_t)s, &qc));
            if (got != ((uint64_t)want & mask) || (qc != 0) != sat) mismatch("vqshlu", (uint32_t)raw, (uint32_t)want, (uint32_t)got, s, BITS);
            ++checked;
        }
        // VQDMULH and VQRDMULH (16-bit lanes), against a spread of second operands.
        if constexpr (BITS == 16) {
            for (int64_t yb = 0; yb <= umax; yb += 251) {
                for (int64_t y : {yb, (int64_t)0x8000, (int64_t)0x7FFF}) {
                    const int64_t sy = y > smax ? y - (umax + 1) : y;
                    for (int rounding = 0; rounding <= 1; ++rounding) {
                        bool sat = false;
                        const int64_t want = saturate((2 * se * sy + (rounding ? 0x8000 : 0)) >> 16, smin, smax, sat);
                        uint32_t qc = 0;
                        const V128 bv = lanes((uint64_t)y);
                        const uint64_t got = lane0(rounding ? VSQRDMULH16(a, bv, &qc) : VSQDMULH16(a, bv, &qc));
                        if (got != ((uint64_t)want & mask) || (qc != 0) != sat) {
                            mismatch(rounding ? "vqrdmulh" : "vqdmulh", (uint32_t)raw, (uint32_t)((uint64_t)want & mask), (uint32_t)got, (int)y, 16);
                        }
                        ++checked;
                    }
                }
            }
        }
    }
    std::printf("integer ops, %d-bit lanes: %ld values checked\n", BITS, checked);
}

}  // namespace

int main() {
    test_estimates();
    test_to_fixed();
    test_recip_step();
    test_int_ops<8>();
    test_int_ops<16>();
    if (failures) {
        std::printf("aot_fp_test: %ld FAILED\n", failures);
        return 1;
    }
    std::printf("aot_fp_test: ALL PASS\n");
    return 0;
}
