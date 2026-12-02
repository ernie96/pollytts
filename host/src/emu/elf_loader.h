// Loads 32-bit ARM ELF executables and shared objects into guest memory the way the Linux
// kernel does for execve: PT_LOAD segments only; the dynamic linker does the rest.
#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

#include "guest_memory.h"

namespace pemu {

// An executable PT_LOAD segment as loaded: guest address, bytes from the file, file offset.
struct ExecSegment {
    uint32_t addr = 0;
    uint32_t len = 0;
    uint64_t offset = 0;
};

struct LoadedElf {
    uint32_t load_bias = 0;  // added to every p_vaddr
    uint32_t entry = 0;      // already biased
    uint32_t phdr = 0;       // guest address of the program headers
    uint32_t phnum = 0;
    uint32_t phent = 0;
    uint32_t end = 0;        // highest mapped address (for brk)
    std::string interp;      // PT_INTERP, empty if none
    std::vector<ExecSegment> exec_segments;
};

// base_hint is used for ET_DYN files; ET_EXEC files load at their own addresses.
std::optional<LoadedElf> load_elf(GuestMemory& mem, const std::filesystem::path& host_path,
                                  uint32_t base_hint, std::string& error);

}  // namespace pemu
