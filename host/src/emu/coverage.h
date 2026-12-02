// Optional record of which guest code runs, for planning ahead-of-time translation (iOS has no JIT).
// Enabled by setting PEMU_COVERAGE to an output file; only the Unicorn backend records blocks.
// Output lines: "MAP <guest addr> <length> <file offset> <guest path>" for executable file
// mappings, and "BB <guest addr> <size> <thumb 0/1> <map>" for each distinct basic block executed,
// where <map> is the 0-based index of the MAP line it ran from (-1 if none).
#pragma once

#include <cstdint>
#include <string>

namespace pemu::coverage {

bool enabled();
void record_map(uint32_t addr, uint32_t len, uint64_t offset, const std::string& path);
void record_block(uint32_t addr, uint32_t size, bool thumb);
// Writes everything recorded so far. Called when a process ends; safe to call more than once.
void flush();

}  // namespace pemu::coverage
