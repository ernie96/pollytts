// aotgen: translates 32-bit ARM guest libraries to C ahead of time.
//
//   aotgen --name NAME --out DIR --mount /guest=HOSTDIR [--mount ...] --cov FILE [--cov ...]
//          [--lib /guest/path ...] [--discover none|closure|linked|exports|all]
//          [--address-taken none|leaf|all] [--count]
//          [--blocks-per-file N] [--max-group N]
//
// Starting points: every block in the coverage files (PEMU_COVERAGE, see host/src/emu/coverage.h)
// and, depending on --discover:
//   none     only blocks inside executed code (milestone 1 behaviour)
//   closure  every direct branch and call target, return address and recognised jump-table
//            target reachable from executed code, executed or not (default)
//   linked   closure, plus functions other libraries of the module import from this one (cross-
//            library calls go through the PLT, an indirect branch) and functions whose address is
//            stored in relocated data at a function start (vtables, callback tables) (default)
//   exports  closure, plus all function symbols and stored code addresses
//   all      exports, plus every function in .ARM.exidx
// It translates every block reached with Dynarmic's A32 frontend and the IR passes the Dynarmic backend uses. Blocks are
// grouped by guest function into C functions (write_c.cpp). Output is keyed by guest library path
// and file offset, not by address.
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <map>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <vector>

#include "dynarmic/ir/basic_block.h"
#include "dynarmic/ir/microinstruction.h"
#include "dynarmic/ir/opcodes.h"
#include "dynarmic/ir/value.h"

#include "aotgen.h"
#include "block_ir.h"
#include "elf_scan.h"
#include "emit_c.h"
#include "emu/kuser_page.h"
#include "write_c.h"

namespace fs = std::filesystem;
using namespace Dynarmic;

namespace aotgen {
namespace {

fs::path u8p(const std::string& s) { return fs::path(std::u8string(s.begin(), s.end())); }

std::string hexs(uint32_t v) {
    char b[16];
    std::snprintf(b, sizeof(b), "%x", v);
    return b;
}

struct Mount {
    std::string guest;
    fs::path host;
};

struct Lib {
    std::string guest_path;
    std::vector<uint8_t> data;
    std::vector<std::pair<uint32_t, uint32_t>> covered;  // merged [start, end) file offsets
    std::set<BlockKey> roots;
    ElfScan elf;
    bool usable = true;
    std::string why_not;
};

struct Options {
    std::string name;
    fs::path out;
    std::vector<Mount> mounts;
    std::vector<fs::path> cov;
    std::vector<std::string> extra_libs;
    enum class Discover { None, Closure, Linked, Exports, All } discover = Discover::Linked;
    bool count_only = false;
    size_t blocks_per_file = 1500;
    size_t max_group = 1200;
    // Linked mode: which code addresses stored in relocated data become roots.
    enum class AddressTaken { None, Leaf, All } address_taken = AddressTaken::All;
    bool gap_fill = true;  // linked mode: also code that starts right after a function's end
};

std::optional<fs::path> to_host(const std::vector<Mount>& mounts, const std::string& guest) {
    const Mount* best = nullptr;
    for (const auto& m : mounts) {
        if (guest.compare(0, m.guest.size(), m.guest) == 0 &&
            (guest.size() == m.guest.size() || guest[m.guest.size()] == '/')) {
            if (!best || m.guest.size() > best->guest.size()) best = &m;
        }
    }
    if (!best) return std::nullopt;
    std::string rest = guest.substr(best->guest.size());
    while (!rest.empty() && rest[0] == '/') rest.erase(0, 1);
    return rest.empty() ? best->host : best->host / u8p(rest);
}

bool read_file(const fs::path& p, std::vector<uint8_t>& out) {
    std::ifstream f(p, std::ios::binary);
    if (!f) return false;
    out.assign(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
    return true;
}

uint64_t fnv1a(const uint8_t* p, size_t n) {
    uint64_t h = 0xcbf29ce484222325ull;
    for (size_t i = 0; i < n; ++i) {
        h ^= p[i];
        h *= 0x100000001b3ull;
    }
    return h;
}

class Generator {
public:
    explicit Generator(const Options& opt) : opt_(opt) {}

    int run() {
        for (const auto& cf : opt_.cov) {
            if (!read_coverage(cf)) return 1;
        }
        for (const auto& p : opt_.extra_libs) lib_for(p);
        if (!opt_.count_only) {
            std::error_code ec;
            fs::create_directories(opt_.out, ec);
            for (const auto& e : fs::directory_iterator(opt_.out, ec)) {
                const std::string fn = e.path().filename().string();
                if (fn.rfind(opt_.name + "_", 0) == 0 && e.path().extension() == ".c") fs::remove(e.path(), ec);
            }
        }
        std::vector<LibOutput> outputs;
        for (auto& lib : libs_) {
            LibOutput lo;
            lo.guest_path = lib.guest_path;
            if (lib.usable) {
                process(lib, lo);
            } else {
                std::fprintf(stderr, "aotgen: skipping %s: %s\n", lib.guest_path.c_str(), lib.why_not.c_str());
            }
            outputs.push_back(std::move(lo));
        }
        std::fprintf(stderr,
                     "aotgen: %zu blocks translated (%zu guest instructions), %zu rejected; %zu function starts "
                     "translated in both modes; %zu jump-table targets; %zu linked roots; %zu after function ends\n",
                     total_blocks_, total_insns_, rejected_, both_modes_, jump_table_targets_, linked_roots_, gap_roots_);
        std::fprintf(stderr, "aotgen: %zu personality routines, %zu exception landing pads, %zu computed ARM code addresses\n",
                     eh_roots_, eh_pads_, arm_computed_);
        for (const auto& [why, n] : reject_reasons_) std::fprintf(stderr, "aotgen:   rejected (%s): %zu\n", why.c_str(), n);
        if (opt_.count_only) {
            std::vector<std::pair<std::string, size_t>> v(op_counts_.begin(), op_counts_.end());
            std::sort(v.begin(), v.end(), [](const auto& a, const auto& b) { return a.second > b.second; });
            std::printf("%zu distinct IR opcodes\n", v.size());
            for (const auto& [nm, c] : v) std::printf("%-40s %10zu\n", nm.c_str(), c);
            return 0;
        }
        write_module(opt_.out, opt_.name, outputs, opt_.blocks_per_file);
        std::ofstream(opt_.out / (opt_.name + "_rejected.txt"), std::ios::binary) << rejected_list_;
        print_emit_stats(estats_);
        return 0;
    }

private:
    size_t lib_for(const std::string& path) {
        auto [it, fresh] = lib_index_.try_emplace(path, libs_.size());
        if (!fresh) return it->second;
        Lib l;
        l.guest_path = path;
        if (path == pemu::kuser::kPath) {
            l.data = pemu::kuser::page();
            l.elf.exec.push_back({0, pemu::kuser::kSize});
        } else if (auto host = to_host(opt_.mounts, path); !host || !read_file(*host, l.data)) {
            l.usable = false;
            l.why_not = "file not found under the mounts";
        } else {
            l.elf = scan_elf(l.data);
            if (l.elf.textrel) {
                l.usable = false;
                l.why_not = "has text relocations";
            }
        }
        libs_.push_back(std::move(l));
        return it->second;
    }

    bool read_coverage(const fs::path& cf) {
        std::ifstream f(cf);
        if (!f) {
            std::fprintf(stderr, "aotgen: cannot read %s\n", cf.string().c_str());
            return false;
        }
        struct Map {
            uint32_t addr, len;
            uint64_t off;
            size_t lib;
        };
        std::vector<Map> maps;
        std::map<size_t, std::vector<std::pair<uint32_t, uint32_t>>> raw;
        size_t unmapped = 0;
        std::string line;
        while (std::getline(f, line)) {
            if (!line.empty() && line.back() == '\r') line.pop_back();  // files written on Windows
            if (line.rfind("MAP ", 0) == 0) {
                std::istringstream ss(line.substr(4));
                std::string addr, path;
                uint32_t len = 0;
                uint64_t off = 0;
                ss >> addr >> len >> off;
                std::getline(ss, path);
                path.erase(0, path.find_first_not_of(' '));
                maps.push_back({static_cast<uint32_t>(std::stoul(addr, nullptr, 16)), len, off, lib_for(path)});
            } else if (line.rfind("BB ", 0) == 0) {
                std::istringstream ss(line.substr(3));
                std::string addr;
                uint32_t size = 0;
                int thumb = 0, map_index = -2;  // -2: not recorded (older files)
                ss >> addr >> size >> thumb;
                if (!(ss >> map_index)) map_index = -2;
                const uint32_t a = static_cast<uint32_t>(std::stoul(addr, nullptr, 16));
                std::optional<std::pair<size_t, uint32_t>> hit;
                for (size_t i = maps.size(); i-- > 0 && !hit;) {
                    if (map_index >= -1 && static_cast<int>(i) != map_index) continue;
                    if (a >= maps[i].addr && a - maps[i].addr < maps[i].len) {
                        hit = {{maps[i].lib, static_cast<uint32_t>(maps[i].off + (a - maps[i].addr))}};
                    }
                }
                if (!hit && a - pemu::kuser::kAddr < pemu::kuser::kSize) {
                    hit = {{lib_for(pemu::kuser::kPath), a - pemu::kuser::kAddr}};  // older files lack its MAP line
                }
                if (!hit) {
                    ++unmapped;
                    continue;
                }
                libs_[hit->first].roots.insert({hit->second, thumb ? 1u : 0u});
                raw[hit->first].push_back({hit->second, hit->second + size});
            }
        }
        for (auto& [li, v] : raw) {
            auto& out = libs_[li].covered;
            v.insert(v.end(), out.begin(), out.end());
            std::sort(v.begin(), v.end());
            out.clear();
            for (const auto& r : v) {
                if (!out.empty() && r.first <= out.back().second) {
                    out.back().second = std::max(out.back().second, r.second);
                } else {
                    out.push_back(r);
                }
            }
        }
        if (unmapped) std::fprintf(stderr, "aotgen: %s: %zu blocks outside any mapping\n", cf.string().c_str(), unmapped);
        return true;
    }

    // Functions reachable from other libraries or through stored pointers.
    void add_linked_roots(const Lib& lib, std::set<BlockKey>& roots) {
        std::set<std::string> imported;
        for (const auto& l : libs_) imported.insert(l.elf.imports.begin(), l.elf.imports.end());
        size_t n = 0;
        for (const auto& [name, at] : lib.elf.exports) {
            if (imported.count(name) && roots.insert({at.first, at.second ? 1u : 0u}).second) ++n;
        }
        // Address-taken code: "leaf" takes only targets without their own exidx entry (small leaf
        // functions the unwinder does not describe), "all" every target in an executable section.
        for (const auto& [off, t] : lib.elf.pointers) {
            if (!lib.elf.in_text(off) || opt_.address_taken == Options::AddressTaken::None) continue;
            if (opt_.address_taken == Options::AddressTaken::Leaf && lib.elf.exidx_starts.count(off)) continue;
            if (roots.insert({off, t ? 1u : 0u}).second) ++n;
        }
        linked_roots_ += n;
    }

    // Function starts the ELF file names, with the instruction set where known.
    void add_static_roots(Lib& lib, std::set<BlockKey>& roots) {
        std::set<uint8_t> cov_modes;
        for (const auto& k : lib.roots) cov_modes.insert(static_cast<uint8_t>(k.upper & 1));
        std::map<uint32_t, bool> known = lib.elf.symbols;
        for (const auto& [off, t] : lib.elf.pointers) {
            if (lib.elf.exidx_starts.count(off) || lib.elf.symbols.count(off)) known[off] = t;
        }
        for (const auto& k : lib.roots) known.emplace(k.offset, (k.upper & 1) != 0);
        for (const auto& [off, t] : known) roots.insert({off, t ? 1u : 0u});
        if (opt_.discover < Options::Discover::All) return;
        for (uint32_t off : lib.elf.exidx_starts) {
            if (known.count(off)) continue;
            std::optional<bool> mode = guess_mode(lib.data, off);
            if (!mode && cov_modes.size() == 1) mode = *cov_modes.begin() != 0;
            if (mode) {
                roots.insert({off, *mode ? 1u : 0u});
            } else {
                roots.insert({off, 0u});
                roots.insert({off, 1u});
                ++both_modes_;
            }
        }
    }

    // An ARM-state code address computed in code (bit 0 clear) that names no known function start:
    // small functions without an exidx entry passed as callbacks, and Thumb-to-ARM long-branch
    // veneers (movw/movt/add ip, pc; bx ip). Accepted where the word there is an unconditional
    // ARM instruction and not data (mapping symbol, literal pool); offset tables and other data
    // rarely have 0xE in the top nibble. The word before must end the code before it (a branch,
    // a return, a call to a function that does not return, padding) or not be an unconditional
    // instruction (a literal pool, a conditional instruction), as before a function start.
    static bool arm_code_at(const Lib& lib, uint32_t off, const std::set<uint32_t>& literal_words) {
        if ((off & 3) || off < 4 || off + 4 > lib.data.size() || lib.elf.mapping_at(off) == 'd' ||
            literal_words.count(off)) {
            return false;
        }
        uint32_t w = 0, prev = 0;
        std::memcpy(&w, lib.data.data() + off, 4);
        std::memcpy(&prev, lib.data.data() + off - 4, 4);
        if ((w >> 28) != 0xE) return false;
        if ((prev >> 28) != 0xE || literal_words.count(off - 4)) return true;
        const bool branch = (prev & 0x0E000000) == 0x0A000000;           // b, bl
        const bool bx = (prev & 0x0FFFFFF0) == 0x012FFF10;               // bx rM
        const bool ldm_pc = (prev & 0x0E108000) == 0x08108000;           // ldm/pop with pc
        const bool ldr_pc = (prev & 0x0C10F000) == 0x0410F000;           // ldr pc, [...]
        const bool mov_pc = (prev & 0x0FFFFFF0) == 0x01A0F000;           // mov pc, rM
        const bool nop = prev == 0xE1A00000 || prev == 0xE320F000;
        return branch || bx || ldm_pc || ldr_pc || mov_pc || nop;
    }

    bool covered(const Lib& lib, uint32_t off) const {
        auto it = std::upper_bound(lib.covered.begin(), lib.covered.end(), std::make_pair(off, UINT32_MAX));
        if (it == lib.covered.begin()) return false;
        --it;
        return off >= it->first && off < it->second;
    }

    void process(Lib& lib, LibOutput& lo) {
        std::set<BlockKey> roots = lib.roots;
        if (opt_.discover == Options::Discover::Linked) add_linked_roots(lib, roots);
        if (opt_.discover >= Options::Discover::Exports) add_static_roots(lib, roots);
        // The unwinder calls the personality routine an .ARM.extab entry names through a pointer
        // (in a shared library, usually this library's PLT entry for __gxx_personality_v0).
        if (opt_.discover >= Options::Discover::Linked) {
            for (const auto& [off, t] : lib.elf.personalities) {
                if (roots.insert({off, t ? 1u : 0u}).second) ++eh_roots_;
            }
        }
        std::set<uint32_t> function_starts(lib.elf.exidx_starts.begin(), lib.elf.exidx_starts.end());
        for (const auto& [off, t] : lib.elf.symbols) function_starts.insert(off);
        auto reachable = [&](uint32_t off) {
            return opt_.discover != Options::Discover::None ? lib.elf.in_exec(off) : covered(lib, off);
        };

        std::deque<BlockKey> work(roots.begin(), roots.end());
        std::set<BlockKey> seen(roots.begin(), roots.end());
        auto enqueue = [&](const BlockKey& k) {
            if (k.offset + 2 <= lib.data.size() && reachable(k.offset) && seen.insert(k).second) work.push_back(k);
        };
        size_t lib_rejected = 0;
        uint32_t folded_lo = UINT32_MAX, folded_hi = 0;
        std::set<uint32_t> literal_words;
        struct Ending {
            uint32_t end;
            bool thumb;
        };
        std::vector<Ending> endings;  // blocks after which control does not fall through
        std::set<uint32_t> eh_done;   // functions whose landing pads were added
        for (;;) {
        while (!work.empty()) {
            const BlockKey key = work.front();
            work.pop_front();
            if (key.offset + 2 > lib.data.size()) continue;
            std::string err;
            auto ir = translate_block(lib.data, lib.elf, key, err);
            if (!ir) {
                reject(err, lib, key);
                ++lib_rejected;
                continue;
            }
            IR::Block& b = *ir->block;
            for (const auto& inst : b) op_counts_[IR::GetNameOf(inst.GetOpcode())]++;

            std::vector<IR::LocationDescriptor> links;
            collect_links(b.GetTerminal(), links);
            if (b.HasConditionFailedLocation()) links.push_back(b.ConditionFailedLocation());
            bool is_call = false;
            for (const auto& inst : b) {
                if (inst.GetOpcode() == IR::Opcode::PushRSB) {
                    links.push_back(IR::LocationDescriptor{inst.GetArg(0).GetU64()});
                    is_call = true;
                }
            }
            using namespace IR::Term;
            const IR::Terminal& term = b.GetTerminal();
            if (is_call) {
                if (auto* x = boost::get<LinkBlock>(&term)) function_starts.insert(static_cast<uint32_t>(x->next.Value()) - kBase1);
                if (auto* x = boost::get<LinkBlockFast>(&term)) function_starts.insert(static_cast<uint32_t>(x->next.Value()) - kBase1);
            }
            for (const auto& l : links) {
                const uint32_t pc = static_cast<uint32_t>(l.Value());
                if (pc < kBase1 || pc - kBase1 >= lib.data.size()) continue;
                enqueue({pc - kBase1, static_cast<uint32_t>(l.Value() >> 32)});
            }
            const uint32_t end = static_cast<uint32_t>(b.EndLocation().Value()) - kBase1;
            if (ir->folded_lo < ir->folded_hi) {
                folded_lo = std::min(folded_lo, ir->folded_lo);
                folded_hi = std::max(folded_hi, ir->folded_hi);
            }
            literal_words.insert(ir->folded_words.begin(), ir->folded_words.end());
            {
                const bool uncond = b.GetCondition() == IR::Cond::AL;
                const bool leaves = boost::get<FastDispatchHint>(&term) || boost::get<ReturnToDispatch>(&term) ||
                                    boost::get<PopRSBHint>(&term) || boost::get<LinkBlock>(&term) ||
                                    boost::get<LinkBlockFast>(&term);
                if (uncond && leaves && !is_call) endings.push_back({end, (key.upper & 1) != 0});
            }
            // Code addresses computed in code (callbacks, function pointers set up with adr/ldr):
            // translate the functions they name.
            if (opt_.discover >= Options::Discover::Linked) {
                for (uint32_t v : ir->address_values) {
                    const uint32_t off = v & ~1u;
                    if (!lib.elf.in_text(off)) continue;
                    const bool known = lib.elf.exidx_starts.count(off) || lib.elf.symbols.count(off);
                    // The PC read by an instruction of this block (it + 8) is not a pointer.
                    const bool pc_read = off >= key.offset && off < end + 8;
                    const bool arm = !known && !(v & 1) && !pc_read && arm_code_at(lib, off, literal_words);
                    if (known || (v & 1) || arm) {
                        if (arm && !seen.count({off, 0u})) ++arm_computed_;
                        enqueue({off, v & 1});
                        function_starts.insert(off);
                    }
                }
            }
            const bool indirect = boost::get<FastDispatchHint>(&term) || boost::get<ReturnToDispatch>(&term);
            if (indirect && !is_call && opt_.discover != Options::Discover::None) {
                const bool thumb = key.upper & 1;
                for (uint32_t size : {4u, 2u}) {
                    if (end < size || (!thumb && size == 2)) continue;
                    for (const auto& [t, tt] : jump_table_targets(lib.data, lib.elf, end - size, thumb)) {
                        enqueue({t, tt ? 1u : 0u});
                        ++jump_table_targets_;
                    }
                }
            }

            TranslatedBlock tb;
            tb.key = key;
            tb.guest_insns = static_cast<uint32_t>(b.CycleCount());
            tb.cond_fail_insns = b.HasConditionFailedLocation() ? static_cast<uint32_t>(b.ConditionFailedCycleCount()) : 0;
            tb.end_offset = end;
            total_insns_ += tb.guest_insns;
            ++total_blocks_;
            if (!opt_.count_only) {
                EmitResult r = emit_block(b, ir->relocs, key, lib.data.size(), estats_);
                if (!r.ok) {
                    reject(r.error, lib, key);
                    ++lib_rejected;
                    continue;
                }
                tb.c_code = std::move(r.code);
                tb.regs_written = r.regs_written;
                tb.ext_written = r.ext_written;
                tb.uses_exclusive = r.uses_exclusive;
                tb.modifies_upper = r.modifies_upper;
            }
            lo.blocks.push_back(std::move(tb));
        }
        if (opt_.discover < Options::Discover::Linked) break;
        std::vector<std::pair<uint32_t, uint32_t>> spans;
        for (const auto& tb : lo.blocks) spans.push_back({tb.key.offset, std::max(tb.end_offset, tb.key.offset + 2)});
        std::sort(spans.begin(), spans.end());
        auto inside = [&](uint32_t off) {
            auto it = std::upper_bound(spans.begin(), spans.end(), std::make_pair(off, UINT32_MAX));
            return it != spans.begin() && off < std::prev(it)->second;
        };
        // Landing pads: when an exception passes through a function, the personality routine
        // enters its cleanup or catch code through the unwinder. Every function with translated
        // code can be on the stack then; its pads run in the function's instruction set.
        size_t added = 0;
        {
            std::map<uint32_t, uint32_t> modes;  // translated block offset -> upper
            for (const auto& tb : lo.blocks) modes.emplace(tb.key.offset, tb.key.upper & 1);
            for (const auto& [fn, ef] : lib.elf.eh_functions) {
                if (eh_done.count(fn)) continue;
                auto it = modes.lower_bound(fn);
                if (it == modes.end() || it->first >= ef.end) continue;
                eh_done.insert(fn);
                for (uint32_t pad : ef.pads) {
                    const BlockKey k{pad, it->second};
                    if (seen.count(k)) continue;
                    enqueue(k);
                    ++added;
                    ++eh_pads_;
                }
            }
        }
        // Code that follows the end of a function (after padding and its literal pool) is usually
        // another function. Functions reached only through pointers the analysis cannot see
        // (computed at run time, passed between libraries) are found this way.
        if (!opt_.gap_fill) {
            if (!added) break;
            continue;
        }
        size_t gap_added = 0;
        for (const auto& e : endings) {
            uint32_t p = e.end;
            const uint32_t step = e.thumb ? 2 : 4;
            for (int n = 0; n < 64 && p + 4 <= lib.data.size(); ++n) {
                uint32_t w = 0;
                std::memcpy(&w, lib.data.data() + p, 4);
                const uint16_t h = static_cast<uint16_t>(w);
                const bool pad = e.thumb ? (h == 0 || h == 0xBF00 || h == 0x46C0 || h == 0xD4D4)
                                         : (w == 0 || w == 0xE1A00000 || w == 0xE320F000);
                if (!pad && !literal_words.count(p & ~3u)) break;
                p += (!pad && literal_words.count(p & ~3u)) ? 4 - (p & 2) : step;
            }
            if (p + 4 > lib.data.size() || !lib.elf.in_text(p) || inside(p)) continue;
            // Only where a function prologue (a push that saves lr) starts; data after a function
            // would otherwise be translated as code.
            {
                uint32_t w = 0;
                std::memcpy(&w, lib.data.data() + p, 4);
                const uint16_t h = static_cast<uint16_t>(w);
                const bool prologue = e.thumb ? ((h & 0xFF00) == 0xB500 || (h == 0xE92D && (w >> 16) & 0x4000))
                                              : ((p & 3) == 0 && (w & 0xFFFF4000) == 0xE92D4000);
                // With mapping symbols the file says which bytes are code of which kind.
                const char kind = lib.elf.mapping_at(p);
                const bool marked_code = kind == (e.thumb ? 't' : 'a');
                if (!prologue && !marked_code) continue;
                if (kind == 'd') continue;
            }
            const BlockKey k{p, e.thumb ? 1u : 0u};
            if (seen.count(k)) continue;
            enqueue(k);
            function_starts.insert(p);
            ++gap_added;
        }
        endings.clear();
        gap_roots_ += gap_added;
        if (!added && !gap_added) break;
        }
        std::sort(lo.blocks.begin(), lo.blocks.end(), [](const auto& a, const auto& b) { return a.key < b.key; });
        std::fprintf(stderr, "aotgen: %s: %zu blocks, %zu rejected, %zu function starts\n", lib.guest_path.c_str(),
                     lo.blocks.size(), lib_rejected, function_starts.size());
        if (lo.blocks.empty()) return;

        // Hash range: everything translated, inside the first executable segment that holds it.
        uint32_t lo_off = UINT32_MAX, hi_off = 0;
        for (const auto& tb : lo.blocks) {
            lo_off = std::min(lo_off, tb.key.offset);
            hi_off = std::max(hi_off, std::max(tb.end_offset, tb.key.offset + 4));
        }
        // Literal-pool bytes folded into the code must be covered by the hash too.
        if (folded_lo < folded_hi) {
            lo_off = std::min(lo_off, folded_lo);
            hi_off = std::max(hi_off, folded_hi);
        }
        hi_off = std::min<uint32_t>(hi_off, static_cast<uint32_t>(lib.data.size()));
        lo.hash_offset = lo_off;
        lo.hash_length = hi_off - lo_off;
        lo.hash = fnv1a(lib.data.data() + lo_off, hi_off - lo_off);

        // One group per guest function (blocks from a function start up to the next), split when
        // very large so the C compiler's work per function stays bounded.
        std::vector<uint32_t> starts(function_starts.begin(), function_starts.end());
        constexpr size_t kMaxGroupInsns = 6000;  // guest instructions per C function
        size_t current = SIZE_MAX, group_insns = 0;
        for (size_t i = 0; i < lo.blocks.size(); ++i) {
            const uint32_t off = lo.blocks[i].key.offset;
            auto it = std::upper_bound(starts.begin(), starts.end(), off);
            const size_t fid = it == starts.begin() ? SIZE_MAX - 1 : static_cast<size_t>(it - starts.begin() - 1);
            if (lo.groups.empty() || fid != current || lo.groups.back().size() >= opt_.max_group ||
                group_insns >= kMaxGroupInsns) {
                lo.groups.emplace_back();
                current = fid;
                group_insns = 0;
            }
            lo.groups.back().push_back(i);
            group_insns += lo.blocks[i].guest_insns;
        }
    }

    void reject(const std::string& why, const Lib& lib, const BlockKey& key) {
        ++rejected_;
        ++reject_reasons_[why.substr(0, 80)];
        // Rejected blocks are listed so a missed address at run time can be traced back.
        rejected_list_ += lib.guest_path + "+0x" + hexs(key.offset) + " upper=0x" + hexs(key.upper) + ": " + why + "\n";
    }

    const Options& opt_;
    std::vector<Lib> libs_;
    std::map<std::string, size_t> lib_index_;
    std::map<std::string, size_t> op_counts_;
    std::map<std::string, size_t> reject_reasons_;
    EmitStats estats_;
    size_t total_blocks_ = 0, total_insns_ = 0, rejected_ = 0, both_modes_ = 0, jump_table_targets_ = 0;
    size_t linked_roots_ = 0;
    std::string rejected_list_;
    size_t gap_roots_ = 0;
    size_t eh_roots_ = 0, eh_pads_ = 0, arm_computed_ = 0;
};

int usage() {
    std::fprintf(stderr,
                 "usage: aotgen --name NAME --out DIR --mount /guest=HOSTDIR [...] --cov FILE [...]\n"
                 "              [--lib /guest/path ...] [--discover none|closure|linked|exports|all]\n"
                 "              [--address-taken none|leaf|all] [--count]\n"
                 "              [--blocks-per-file N]\n"
                 "              [--max-group N]\n");
    return 2;
}

}  // namespace
}  // namespace aotgen

int main(int argc, char** argv) {
    using aotgen::u8p;
    aotgen::Options opt;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        auto next = [&]() -> std::string { return i + 1 < argc ? argv[++i] : std::string(); };
        if (a == "--name") {
            opt.name = next();
        } else if (a == "--out") {
            opt.out = u8p(next());
        } else if (a == "--mount") {
            const std::string m = next();
            const size_t eq = m.find('=');
            if (eq == std::string::npos) return aotgen::usage();
            opt.mounts.push_back({m.substr(0, eq), u8p(m.substr(eq + 1))});
        } else if (a == "--cov") {
            opt.cov.push_back(u8p(next()));
        } else if (a == "--lib") {
            opt.extra_libs.push_back(next());
        } else if (a == "--no-discover") {
            opt.discover = aotgen::Options::Discover::None;
        } else if (a == "--discover") {
            const std::string m = next();
            using D = aotgen::Options::Discover;
            if (m == "none") opt.discover = D::None;
            else if (m == "closure") opt.discover = D::Closure;
            else if (m == "linked") opt.discover = D::Linked;
            else if (m == "exports") opt.discover = D::Exports;
            else if (m == "all") opt.discover = D::All;
            else return aotgen::usage();
        } else if (a == "--address-taken") {
            const std::string m = next();
            using A = aotgen::Options::AddressTaken;
            if (m == "none") opt.address_taken = A::None;
            else if (m == "leaf") opt.address_taken = A::Leaf;
            else if (m == "all") opt.address_taken = A::All;
            else return aotgen::usage();
        } else if (a == "--no-gap-fill") {
            opt.gap_fill = false;
        } else if (a == "--count") {
            opt.count_only = true;
        } else if (a == "--max-group") {
            opt.max_group = std::max<size_t>(1, std::strtoul(next().c_str(), nullptr, 10));
        } else if (a == "--blocks-per-file") {
            opt.blocks_per_file = std::max<size_t>(1, std::strtoul(next().c_str(), nullptr, 10));
        } else {
            return aotgen::usage();
        }
    }
    if ((opt.cov.empty() && opt.extra_libs.empty()) || (!opt.count_only && (opt.name.empty() || opt.out.empty()))) {
        return aotgen::usage();
    }
    return aotgen::Generator(opt).run();
}
