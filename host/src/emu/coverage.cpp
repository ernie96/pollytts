#include "coverage.h"

#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <map>
#include <tuple>
#include <vector>

namespace pemu::coverage {

namespace {

struct MapEntry {
    uint32_t addr;
    uint32_t len;
    uint64_t offset;
    std::string path;
};

struct State {
    std::mutex mu;
    std::vector<MapEntry> maps;
    // Block -> index of the newest mapping that contained it when it first ran (-1: none).
    // Resolving at run time matters when a library is unmapped and another mapped over it.
    std::map<std::tuple<uint32_t, uint32_t, bool>, int> blocks;
};

State& state() {
    static State s;
    return s;
}

const char* out_path() {
    static const char* p = std::getenv("PEMU_COVERAGE");
    return p && *p ? p : nullptr;
}

}  // namespace

bool enabled() { return out_path() != nullptr; }

void record_map(uint32_t addr, uint32_t len, uint64_t offset, const std::string& path) {
    if (!enabled()) return;
    auto& s = state();
    std::lock_guard lock(s.mu);
    s.maps.push_back({addr, len, offset, path});
}

void record_block(uint32_t addr, uint32_t size, bool thumb) {
    auto& s = state();
    std::lock_guard lock(s.mu);
    auto [it, fresh] = s.blocks.try_emplace({addr, size, thumb}, -1);
    if (!fresh) return;
    for (size_t i = s.maps.size(); i-- > 0;) {
        if (addr >= s.maps[i].addr && addr - s.maps[i].addr < s.maps[i].len) {
            it->second = static_cast<int>(i);
            break;
        }
    }
}

void flush() {
    if (!enabled()) return;
    auto& s = state();
    std::lock_guard lock(s.mu);
    std::FILE* f = std::fopen(out_path(), "w");
    if (!f) {
        std::fprintf(stderr, "pemu: cannot write coverage file %s\n", out_path());
        return;
    }
    for (const auto& m : s.maps) {
        std::fprintf(f, "MAP %08x %u %llu %s\n", m.addr, m.len,
                     static_cast<unsigned long long>(m.offset), m.path.c_str());
    }
    for (const auto& [key, map_index] : s.blocks) {
        const auto& [addr, size, thumb] = key;
        std::fprintf(f, "BB %08x %u %d %d\n", addr, size, thumb ? 1 : 0, map_index);
    }
    std::fclose(f);
}

}  // namespace pemu::coverage
