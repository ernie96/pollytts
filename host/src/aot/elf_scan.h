// Static code discovery for aotgen: what a 32-bit ARM ELF file says about where its code is.
#pragma once

#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace aotgen {

struct ElfScan {
    struct Load {
        uint32_t vaddr, offset, filesz, flags;
    };
    std::vector<Load> loads;
    std::vector<std::pair<uint32_t, uint32_t>> exec;  // executable [start, end) file offsets
    std::vector<std::pair<uint32_t, uint32_t>> text;  // executable sections (code, not read-only data)
    std::set<uint32_t> exidx_starts;                   // function starts from .ARM.exidx (file offsets)
    std::map<uint32_t, bool> symbols;                  // function symbols: file offset -> Thumb
    std::map<uint32_t, bool> pointers;                 // code addresses stored in data (R_ARM_RELATIVE)
    std::map<std::string, std::pair<uint32_t, bool>> exports;  // dynamic function symbols defined here
    std::set<std::string> imports;                     // dynamic symbols this file needs from others
    std::map<uint32_t, char> mapping;                  // ARM mapping symbols: offset -> 'a', 't' or 'd'
    // C++ exception handling (.ARM.extab entries of the generic model). The unwinder reaches this
    // code only through pointers: the personality routine each entry names (file offset -> Thumb),
    // and the landing pads in each function's GCC call-site table (__gxx_personality_v0 and
    // __gcc_personality_v0 format), entered in the mode of the function that throws through them.
    std::map<uint32_t, bool> personalities;
    struct EhFunction {
        uint32_t end;                 // file offset of the next function in .ARM.exidx
        std::vector<uint32_t> pads;   // landing pads (file offsets)
    };
    std::map<uint32_t, EhFunction> eh_functions;       // function start (file offset) -> its pads
    // Kind of the bytes at offset by the mapping symbols ('a' ARM, 't' Thumb, 'd' data), 0 if none.
    char mapping_at(uint32_t offset) const;
    bool textrel = false;

    std::optional<uint32_t> vaddr_to_offset(uint32_t vaddr) const;
    std::optional<uint32_t> offset_to_vaddr(uint32_t offset) const;
    bool in_exec(uint32_t offset) const;
    // In an executable section; without section headers, anywhere executable.
    bool in_text(uint32_t offset) const;
};

// Parses program headers, the exidx table, symbol tables and relocations. Unknown or
// malformed parts are skipped; the result is then just smaller.
ElfScan scan_elf(const std::vector<uint8_t>& data);

// Guess whether a function start with no other evidence is Thumb (true) or ARM (false), or both
// plausible (nullopt).
std::optional<bool> guess_mode(const std::vector<uint8_t>& data, uint32_t offset);

// Targets of a jump table ending at the indirect branch whose instruction starts at insn_offset.
// Recognises Thumb TBB/TBH and ARM "add pc, pc, rM, lsl #2" / "ldr pc, [pc, rM, lsl #2]" with a
// "cmp rM, #imm" bound shortly before, and GCC's position-independent tables of offsets (ARM
// "add pc, rT, rO" and Thumb-2 "adr; ldr.w; add; bx"). Returns (file offset, Thumb) pairs.
std::vector<std::pair<uint32_t, bool>> jump_table_targets(const std::vector<uint8_t>& data, const ElfScan& elf,
                                                          uint32_t insn_offset, bool thumb);

}  // namespace aotgen
