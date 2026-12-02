// aotgen: one guest block through Dynarmic's A32 frontend and IR passes.
#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "dynarmic/ir/basic_block.h"
#include "dynarmic/ir/location_descriptor.h"
#include "dynarmic/ir/terminal.h"

#include "aotgen.h"
#include "elf_scan.h"

namespace aotgen {

struct BlockIR {
    std::unique_ptr<Dynarmic::IR::Block> block;  // translated with file offset 0 at kBase1
    RelocMask relocs;                            // immediates that are code addresses
    // Code addresses the block computes as values (not as branch targets or load addresses):
    // file offset with bit 0 set for Thumb. Candidates for indirect call targets.
    std::vector<uint32_t> address_values;
    // File bytes folded into constants (literal pool loads), as [lo, hi); lo > hi if none.
    uint32_t folded_lo = UINT32_MAX, folded_hi = 0;
    std::vector<uint32_t> folded_words;  // file offsets of the literal words read
};

// Translates the block at key in data (a whole library file). Returns null with err set if the
// frontend rejects it (an assertion inside Dynarmic counts as a rejection; it is caught) or if
// PC-derived immediates cannot be told apart from constants.
// Loads from the library's executable segments with a constant address (literal pools) are
// folded into constants, as Dynarmic's A32ConstantMemoryReads pass does for read-only memory.
std::unique_ptr<BlockIR> translate_block(const std::vector<uint8_t>& data, const ElfScan& elf, const BlockKey& key,
                                         std::string& err);

// Direct successors named by a terminal (links and conditional links).
void collect_links(const Dynarmic::IR::Terminal& t, std::vector<Dynarmic::IR::LocationDescriptor>& out);

}  // namespace aotgen
