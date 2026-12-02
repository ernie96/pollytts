// aotgen: ahead-of-time translation of 32-bit ARM guest code to C.
// Shared declarations of the driver (aotgen.cpp), block translation (block_ir.cpp), static
// discovery (elf_scan.cpp), C emission per block (emit_c.cpp) and per function (write_c.cpp).
#pragma once

#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace aotgen {

// Canonical guest address of file offset 0 while translating. The frontend is run a second time at
// kBase2 so that immediates derived from the PC can be told apart from plain constants.
constexpr uint32_t kBase1 = 0x10000000;
constexpr uint32_t kBase2 = 0x50000000;
constexpr uint32_t kDelta = kBase2 - kBase1;

struct BlockKey {
    uint32_t offset;  // file offset of the first instruction
    uint32_t upper;   // Dynarmic upper location descriptor (T, E, IT, FPSCR mode)
    bool operator<(const BlockKey& o) const {
        return offset != o.offset ? offset < o.offset : upper < o.upper;
    }
    bool operator==(const BlockKey& o) const { return offset == o.offset && upper == o.upper; }
};

// Which immediates of an instruction are code addresses (relative to the library base).
// Indexed by instruction position in the block; bit i set = argument i is relative.
using RelocMask = std::vector<uint32_t>;

struct TranslatedBlock {
    BlockKey key;
    uint32_t guest_insns = 0;      // instructions in the block (ticks)
    uint32_t cond_fail_insns = 0;  // instructions counted when the entry condition fails
    uint32_t end_offset = 0;       // file offset just past the last instruction
    uint32_t regs_written = 0;     // bit n: the block writes rn
    uint32_t ext_written = 0;      // bit n: the block writes Dn
    bool uses_exclusive = false;
    bool modifies_upper = false;
    std::string c_code;            // the C block body, with markers (see emit_c.h)
};

}  // namespace aotgen
