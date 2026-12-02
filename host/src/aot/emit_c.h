// Dynarmic IR (A32) to C. One C function body per IR block; see aot_rt.h for the runtime it uses.
#pragma once

#include <cstddef>
#include <map>
#include <string>

#include "aotgen.h"

namespace Dynarmic::IR {
class Block;
}  // namespace Dynarmic::IR

namespace aotgen {

struct EmitStats {
    std::map<std::string, size_t> unsupported;  // opcode -> blocks rejected because of it
    size_t blocks = 0;
    size_t bytes = 0;
};

struct EmitResult {
    bool ok = false;
    std::string code;
    std::string error;
    uint32_t regs_written = 0;  // bit n: the block writes guest register rn
    uint32_t ext_written = 0;   // bit n: the block writes Dn
    bool uses_exclusive = false;
    bool modifies_upper = false;  // the block may change c->upper before its exit
};

// The block body uses the locals r0-r15, nzcv and ic of its C function and the markers described
// in emit_c.cpp (AOT_LINK, AOT_CALL, AOT_ICALL, AOT_IND, AOT_EXIT, AOT_SYNC, AOT_RELOAD).
EmitResult emit_block(Dynarmic::IR::Block& block, const RelocMask& relocs, const BlockKey& key, size_t lib_size,
                      EmitStats& stats);
void print_emit_stats(const EmitStats& stats);

}  // namespace aotgen
