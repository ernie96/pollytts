// aotgen: assembles translated blocks into C functions and writes the module's files.
#pragma once

#include <filesystem>
#include <string>
#include <vector>

#include "aotgen.h"

namespace aotgen {

struct LibOutput {
    std::string guest_path;
    std::vector<TranslatedBlock> blocks;   // sorted by key
    std::vector<std::vector<size_t>> groups;  // indices into blocks; one C function each
    uint32_t hash_offset = 0, hash_length = 0;
    uint64_t hash = 0;
};

// Writes NAME_<lib>_<part>.c for every library and NAME_index.c. blocks_per_file bounds the size of
// each .c file (groups are never split across files).
void write_module(const std::filesystem::path& out, const std::string& name, const std::vector<LibOutput>& libs,
                  size_t blocks_per_file);

}  // namespace aotgen
