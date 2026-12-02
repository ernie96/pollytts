#include "elf_scan.h"

#include <algorithm>
#include <cstring>

namespace aotgen {

namespace {

constexpr uint32_t kPtLoad = 1;
constexpr uint32_t kPtDynamic = 2;
constexpr uint32_t kPtArmExidx = 0x70000001;
constexpr uint32_t kPfX = 1;
constexpr uint32_t kShtSymtab = 2;
constexpr uint32_t kShtRel = 9;
constexpr uint32_t kShtDynsym = 11;
constexpr uint32_t kRArmRelative = 23;

struct Reader {
    const std::vector<uint8_t>& d;
    bool ok(uint64_t off, uint64_t n) const { return off + n <= d.size(); }
    uint16_t u16(uint64_t off) const {
        uint16_t v = 0;
        if (ok(off, 2)) std::memcpy(&v, d.data() + off, 2);
        return v;
    }
    uint32_t u32(uint64_t off) const {
        uint32_t v = 0;
        if (ok(off, 4)) std::memcpy(&v, d.data() + off, 4);
        return v;
    }
};

uint32_t arm_imm(uint32_t w) {
    const uint32_t imm8 = w & 0xFF, rot = ((w >> 8) & 0xF) * 2;
    return rot ? (imm8 >> rot) | (imm8 << (32 - rot)) : imm8;
}

void add_symbols(const Reader& r, const ElfScan& e, uint32_t off, uint32_t size, ElfScan& out) {
    for (uint32_t p = off; p + 16 <= off + size && r.ok(p, 16); p += 16) {
        const uint32_t value = r.u32(p + 4);
        const uint8_t info = r.d[p + 12];
        const uint16_t shndx = r.u16(p + 14);
        if ((info & 0xF) != 2 || shndx == 0 || value == 0) continue;  // STT_FUNC, defined
        const auto fo = e.vaddr_to_offset(value & ~1u);
        if (fo && e.in_exec(*fo)) out.symbols[*fo] = value & 1;
    }
}

// Names in .dynsym: functions it defines (callable from other libraries through the PLT) and
// symbols it imports.
void add_dynamic_names(const Reader& r, uint32_t off, uint32_t size, uint32_t str_off, uint32_t str_size,
                       ElfScan& out) {
    for (uint32_t p = off; p + 16 <= off + size && r.ok(p, 16); p += 16) {
        const uint32_t name = r.u32(p), value = r.u32(p + 4);
        const uint8_t info = r.d[p + 12];
        const uint16_t shndx = r.u16(p + 14);
        if (name == 0 || name >= str_size || !r.ok(str_off + name, 1)) continue;
        const char* s = reinterpret_cast<const char*>(r.d.data() + str_off + name);
        const std::string n(s, strnlen(s, str_size - name));
        if (shndx == 0) {
            out.imports.insert(n);
        } else if ((info & 0xF) == 2 && value) {
            const auto fo = out.vaddr_to_offset(value & ~1u);
            if (fo && out.in_exec(*fo)) out.exports[n] = {*fo, (value & 1) != 0};
        }
    }
}

// Code addresses stored in data: R_ARM_RELATIVE (the word holds the address) and R_ARM_ABS32 /
// R_ARM_JUMP_SLOT (calls within a library to its own exported functions go through its PLT) /
// R_ARM_GLOB_DAT against a function defined in this file (symbol value plus the word).
void add_relocs(const Reader& r, uint32_t off, uint32_t size, uint32_t sym_off, uint32_t sym_size, ElfScan& out) {
    for (uint32_t p = off; p + 8 <= off + size && r.ok(p, 8); p += 8) {
        const uint32_t info = r.u32(p + 4), type = info & 0xFF, sym = info >> 8;
        const auto where = out.vaddr_to_offset(r.u32(p));
        if (!where || !r.ok(*where, 4)) continue;
        uint32_t value = 0;
        if (type == kRArmRelative) {
            value = r.u32(*where);
        } else if ((type == 2 || type == 21 || type == 22) && sym && sym_size && uint64_t(sym) * 16 + 16 <= sym_size) {
            const uint32_t s = sym_off + sym * 16;
            if (!r.ok(s, 16) || r.u16(s + 14) == 0 || (r.d[s + 12] & 0xF) != 2) continue;  // defined function
            value = r.u32(s + 4) + (type == 2 ? r.u32(*where) : 0);
        } else {
            continue;
        }
        const auto fo = out.vaddr_to_offset(value & ~1u);
        if (fo && out.in_exec(*fo)) out.pointers[*fo] = value & 1;
    }
}

int32_t prel31(uint32_t w) {
    w &= 0x7FFFFFFF;
    return static_cast<int32_t>((w & 0x40000000) ? (w | 0x80000000) : w);
}

// Reads the LSDA of one function (GCC's except_table format) and returns its landing pads as
// virtual addresses, or nothing when the data does not parse as such a table with every call site
// and landing pad inside [fn, fn_end).
struct LsdaReader {
    const Reader& r;
    const ElfScan& e;
    uint64_t p;    // file offset
    uint64_t end;  // file offset limit
    bool ok = true;

    uint8_t byte() {
        if (p >= end || !r.ok(p, 1)) {
            ok = false;
            return 0;
        }
        return r.d[p++];
    }
    uint32_t uleb() {
        uint32_t v = 0;
        for (int shift = 0; ok; shift += 7) {
            const uint8_t b = byte();
            if (shift < 32) v |= static_cast<uint32_t>(b & 0x7F) << shift;
            if (!(b & 0x80)) break;
            if (shift > 28) ok = false;
        }
        return v;
    }
    uint32_t fixed(unsigned n) {
        uint32_t v = 0;
        for (unsigned i = 0; i < n; ++i) v |= static_cast<uint32_t>(byte()) << (8 * i);
        return v;
    }
    // DW_EH_PE_* value: absptr, uleb128, udata2/4, sleb128, sdata2/4; optionally pc-relative.
    uint32_t encoded(uint8_t enc) {
        const auto here = e.offset_to_vaddr(static_cast<uint32_t>(p));
        uint32_t v = 0;
        switch (enc & 0x0F) {
        case 0x00: case 0x03: case 0x0B: v = fixed(4); break;
        case 0x01: v = uleb(); break;
        case 0x02: v = fixed(2); break;
        case 0x0A: v = static_cast<uint32_t>(static_cast<int32_t>(static_cast<int16_t>(fixed(2)))); break;
        case 0x09: {
            uint32_t r0 = 0;
            int shift = 0;
            uint8_t b = 0;
            do {
                b = byte();
                if (shift < 32) r0 |= static_cast<uint32_t>(b & 0x7F) << shift;
                shift += 7;
            } while ((b & 0x80) && ok && shift < 35);
            if (shift < 32 && (b & 0x40)) r0 |= ~0u << shift;
            v = r0;
            break;
        }
        default: ok = false; return 0;
        }
        switch (enc & 0x70) {
        case 0x00: break;
        case 0x10:
            if (!here) ok = false;
            else v += *here;
            break;
        default: ok = false;
        }
        if (enc & 0x80) ok = false;  // indirect: not used for call sites or LPStart
        return v;
    }
};

std::optional<std::vector<uint32_t>> parse_gcc_lsda(const Reader& r, const ElfScan& e, uint32_t lsda,
                                                     uint32_t fn, uint32_t fn_end) {
    constexpr uint32_t kMaxTable = 1u << 20;
    LsdaReader in{r, e, lsda, r.d.size()};
    uint32_t lp_start = fn;
    const uint8_t lp_enc = in.byte();
    if (lp_enc != 0xFF) lp_start = in.encoded(lp_enc);
    if (in.byte() != 0xFF) in.uleb();  // type table offset
    const uint8_t cs_enc = in.byte();
    const uint32_t cs_len = in.uleb();
    if (!in.ok || cs_len > kMaxTable) return std::nullopt;
    const uint64_t cs_end = in.p + cs_len;
    std::vector<uint32_t> pads;
    while (in.ok && in.p < cs_end) {
        const uint32_t start = in.encoded(cs_enc), len = in.encoded(cs_enc), lp = in.encoded(cs_enc);
        in.uleb();  // action
        if (!in.ok) return std::nullopt;
        if (uint64_t(fn) + start + len > fn_end) return std::nullopt;
        if (!lp) continue;
        const uint32_t pad = (lp_start & ~1u) + lp;
        if (pad < fn || pad >= fn_end) return std::nullopt;
        pads.push_back(pad);
    }
    if (!in.ok || in.p != cs_end) return std::nullopt;
    return pads;
}

// .ARM.exidx entries that point to an .ARM.extab entry of the generic model (word 0 a prel31 to
// the personality routine, then unwind opcodes, then the language-specific data).
void add_exception_handling(const Reader& r, uint32_t off, uint32_t vaddr, uint32_t size, ElfScan& e) {
    struct Entry {
        uint32_t fn, word1_vaddr, word1;
    };
    std::vector<Entry> entries;
    for (uint32_t k = 0; k + 8 <= size && r.ok(off + k, 8); k += 8) {
        entries.push_back({(vaddr + k + static_cast<uint32_t>(prel31(r.u32(off + k)))) & ~1u, vaddr + k + 4,
                           r.u32(off + k + 4)});
    }
    std::sort(entries.begin(), entries.end(), [](const Entry& a, const Entry& b) { return a.fn < b.fn; });
    for (size_t i = 0; i < entries.size(); ++i) {
        const Entry& en = entries[i];
        if (en.word1 == 1 || (en.word1 & 0x80000000)) continue;  // EXIDX_CANTUNWIND, inline compact
        const uint32_t tab = en.word1_vaddr + static_cast<uint32_t>(prel31(en.word1));
        const auto to = e.vaddr_to_offset(tab);
        if (!to || !r.ok(*to, 8)) continue;
        const uint32_t h = r.u32(*to);
        // Compact model (__aeabi_unwind_cpp_pr0/1/2): GCC writes no descriptors for pr1/pr2, so
        // there are no landing pads to find here.
        if (h & 0x80000000) continue;
        const uint32_t pr = tab + static_cast<uint32_t>(prel31(h));
        const auto pro = e.vaddr_to_offset(pr & ~1u);
        if (!pro || !e.in_exec(*pro)) continue;
        e.personalities[*pro] = pr & 1;
        // _Unwind_GetLanguageSpecificData: skip the personality word and the unwind opcode words.
        const uint32_t extra = r.u32(*to + 4) >> 24;
        const uint32_t lsda = *to + 8 + 4 * extra;
        uint32_t fn_end = UINT32_MAX;
        for (size_t j = i + 1; j < entries.size(); ++j) {
            if (entries[j].fn != en.fn) {
                fn_end = entries[j].fn;
                break;
            }
        }
        const auto fo = e.vaddr_to_offset(en.fn);
        if (!fo || !e.in_exec(*fo)) continue;
        if (fn_end == UINT32_MAX) {
            for (const auto& l : e.loads) {
                if (en.fn >= l.vaddr && en.fn - l.vaddr < l.filesz) fn_end = l.vaddr + l.filesz;
            }
        }
        const auto pads = parse_gcc_lsda(r, e, lsda, en.fn, fn_end);
        if (!pads || pads->empty()) continue;
        auto& ef = e.eh_functions[*fo];
        ef.end = *fo + (fn_end - en.fn);
        for (uint32_t pad : *pads) {
            if (const auto po = e.vaddr_to_offset(pad); po && e.in_exec(*po)) ef.pads.push_back(*po);
        }
    }
}

// "cmp rM, #imm" (16-bit or cmp.w) within the 16 bytes before at.
std::optional<uint32_t> thumb_cmp_bound(const Reader& r, uint32_t at, uint32_t rm) {
    for (uint32_t back = 2; back <= 16 && back <= at; back += 2) {
        const uint16_t h = r.u16(at - back), h2 = r.u16(at - back + 2);
        if (rm < 8 && (h & 0xFF00u) == (0x2800u | (rm << 8))) return h & 0xFFu;
        if (h == static_cast<uint16_t>(0xF1B0 | rm) && (h2 & 0x8F00) == 0x0F00 && !(h & 0x0400) && (h2 & 0x7000) == 0) {
            return h2 & 0xFF;
        }
    }
    return std::nullopt;
}

// GCC's position-independent Thumb-2 tables (words holding offsets from the table start, with the
// Thumb bit), ending at the 16-bit "bx rT" at insn_offset:
//   cmp rI, #N ; b(hi) ... ; adr rT, table ; ldr.w rO, [rT, rI, lsl #2] ; add rT, rO ; bx rT
std::vector<std::pair<uint32_t, bool>> thumb_pic_table_targets(const Reader& r, const ElfScan& elf, uint32_t at) {
    std::vector<std::pair<uint32_t, bool>> out;
    constexpr uint32_t kMaxEntries = 4096;
    const uint32_t rt = (r.u16(at) >> 3) & 0xF;
    if (at < 8) return out;
    // add rT, rO (ADD register T2, rdn == rT)
    const uint32_t add = r.u16(at - 2);
    if ((add & 0xFF00) != 0x4400 || ((add & 7) | ((add >> 4) & 8)) != rt) return out;
    const uint32_t ro = (add >> 3) & 0xF;
    // ldr.w rO, [rT, rI, lsl #2]
    const uint32_t l1 = r.u16(at - 6), l2 = r.u16(at - 4);
    if (l1 != (0xF850 | rt) || (l2 >> 12) != ro || (l2 & 0x0FC0) != 0 || ((l2 >> 4) & 3) != 2) return out;
    const uint32_t ri = l2 & 0xF;
    // adr rT, #imm (16-bit) or adr.w / addw rT, pc, #imm
    std::optional<uint32_t> base;
    uint32_t adr_at = 0;
    const uint32_t a = r.u16(at - 8);
    if ((a & 0xF800) == 0xA000 && ((a >> 8) & 7) == rt) {
        adr_at = at - 8;
        base = ((adr_at + 4) & ~3u) + (a & 0xFF) * 4;
    } else if (at >= 10) {
        const uint32_t b1 = r.u16(at - 10), b2 = r.u16(at - 8);
        if ((b1 & 0xFBFF) == 0xF20F && !(b2 & 0x8000) && ((b2 >> 8) & 0xF) == rt) {
            adr_at = at - 10;
            const uint32_t imm = ((b1 >> 10) & 1) << 11 | ((b2 >> 12) & 7) << 8 | (b2 & 0xFF);
            base = ((adr_at + 4) & ~3u) + imm;
        }
    }
    if (!base) return out;
    const auto bound = thumb_cmp_bound(r, adr_at, ri);
    if (!bound || *bound >= kMaxEntries) return out;
    for (uint32_t i = 0; i <= *bound; ++i) {
        if (!r.ok(*base + 4 * i, 4)) break;
        const uint32_t t = *base + r.u32(*base + 4 * i);
        if (elf.in_exec(t & ~1u)) out.push_back({t & ~1u, (t & 1) != 0});
    }
    return out;
}

}  // namespace

std::optional<uint32_t> ElfScan::offset_to_vaddr(uint32_t offset) const {
    for (const auto& l : loads) {
        if (offset >= l.offset && offset - l.offset < l.filesz) return l.vaddr + (offset - l.offset);
    }
    return std::nullopt;
}

char ElfScan::mapping_at(uint32_t offset) const {
    auto it = mapping.upper_bound(offset);
    if (it == mapping.begin()) return 0;
    return std::prev(it)->second;
}

std::optional<uint32_t> ElfScan::vaddr_to_offset(uint32_t vaddr) const {
    for (const auto& l : loads) {
        if (vaddr >= l.vaddr && vaddr - l.vaddr < l.filesz) return l.offset + (vaddr - l.vaddr);
    }
    return std::nullopt;
}

bool ElfScan::in_text(uint32_t offset) const {
    if (text.empty()) return in_exec(offset);
    for (const auto& [a, b] : text) {
        if (offset >= a && offset < b) return true;
    }
    return false;
}

bool ElfScan::in_exec(uint32_t offset) const {
    for (const auto& [a, b] : exec) {
        if (offset >= a && offset < b) return true;
    }
    return false;
}

ElfScan scan_elf(const std::vector<uint8_t>& data) {
    ElfScan e;
    const Reader r{data};
    if (data.size() < 52 || std::memcmp(data.data(), "\x7f" "ELF", 4) != 0 || data[4] != 1) return e;
    const uint32_t phoff = r.u32(28), shoff = r.u32(32);
    const uint16_t phnum = r.u16(44), shnum = r.u16(48);
    uint32_t dyn_off = 0, dyn_size = 0;
    for (uint16_t i = 0; i < phnum; ++i) {
        const uint64_t ph = phoff + uint64_t(i) * 32;
        if (!r.ok(ph, 32)) break;
        const uint32_t type = r.u32(ph), off = r.u32(ph + 4), vaddr = r.u32(ph + 8), filesz = r.u32(ph + 16),
                       flags = r.u32(ph + 24);
        if (type == kPtLoad) {
            e.loads.push_back({vaddr, off, filesz, flags});
            if (flags & kPfX) e.exec.push_back({off, off + filesz});
        } else if (type == kPtDynamic) {
            dyn_off = off;
            dyn_size = r.u32(ph + 16);
        }
    }
    // Exception index: one entry per function, word 0 is a prel31 offset to the function.
    for (uint16_t i = 0; i < phnum; ++i) {
        const uint64_t ph = phoff + uint64_t(i) * 32;
        if (!r.ok(ph, 32) || r.u32(ph) != kPtArmExidx) continue;
        const uint32_t off = r.u32(ph + 4), vaddr = r.u32(ph + 8), size = r.u32(ph + 16);
        for (uint32_t k = 0; k + 8 <= size && r.ok(off + k, 8); k += 8) {
            const uint32_t w = r.u32(off + k) & 0x7FFFFFFF;
            const uint32_t rel = (w & 0x40000000) ? (w | 0x80000000) : w;
            const uint32_t fn = vaddr + k + rel;
            const auto fo = e.vaddr_to_offset(fn & ~1u);
            if (!fo || !e.in_exec(*fo)) continue;
            e.exidx_starts.insert(*fo);
            if (fn & 1) e.symbols[*fo] = true;
        }
        add_exception_handling(r, off, vaddr, size, e);
    }
    bool have_sections = false;
    for (uint16_t i = 0; i < shnum; ++i) {
        const uint64_t sh = shoff + uint64_t(i) * 40;
        if (!r.ok(sh, 40)) break;
        const uint32_t type = r.u32(sh + 4), off = r.u32(sh + 16), size = r.u32(sh + 20);
        if (type == kShtSymtab) {
            // Mapping symbols $a, $t, $d (optionally with a .suffix) mark ARM code, Thumb code and data.
            const uint32_t link = r.u32(sh + 24);
            const uint64_t str = shoff + uint64_t(link) * 40;
            if (link < shnum && r.ok(str, 40)) {
                const uint32_t str_off = r.u32(str + 16), str_size = r.u32(str + 20);
                for (uint32_t p = off; p + 16 <= off + size && r.ok(p, 16); p += 16) {
                    const uint32_t name = r.u32(p), value = r.u32(p + 4);
                    if ((r.d[p + 12] & 0xF) != 0 || name + 2 >= str_size || !r.ok(str_off + name, 3)) continue;
                    const char* nm = reinterpret_cast<const char*>(r.d.data() + str_off + name);
                    if (nm[0] != '$' || (nm[1] != 'a' && nm[1] != 't' && nm[1] != 'd') || (nm[2] != 0 && nm[2] != '.')) continue;
                    if (const auto fo = e.vaddr_to_offset(value)) e.mapping[*fo] = nm[1];
                }
            }
        }
        if (type == kShtDynsym || type == kShtSymtab) {
            add_symbols(r, e, off, size, e);
            have_sections = true;
            const uint32_t link = r.u32(sh + 24);
            const uint64_t str = shoff + uint64_t(link) * 40;
            if (type == kShtDynsym && link < shnum && r.ok(str, 40)) {
                add_dynamic_names(r, off, size, r.u32(str + 16), r.u32(str + 20), e);
            }
        } else if (type == 1 && (r.u32(sh + 8) & 4) && size) {  // SHT_PROGBITS, SHF_EXECINSTR
            e.text.push_back({off, off + size});
        } else if (type == kShtRel) {
            const uint32_t link = r.u32(sh + 24);
            const uint64_t symsh = shoff + uint64_t(link) * 40;
            const bool sym_ok = link && link < shnum && r.ok(symsh, 40);
            add_relocs(r, off, size, sym_ok ? r.u32(symsh + 16) : 0, sym_ok ? r.u32(symsh + 20) : 0, e);
            have_sections = true;
        }
    }
    // Without section headers, use the dynamic segment (DT_REL/DT_RELSZ, DT_TEXTREL, DT_FLAGS).
    for (uint32_t p = dyn_off; dyn_size && p + 8 <= dyn_off + dyn_size && r.ok(p, 8); p += 8) {
        const uint32_t tag = r.u32(p), val = r.u32(p + 4);
        if (tag == 0) break;
        if (tag == 22 || (tag == 30 && (val & 4))) e.textrel = true;
    }
    if (!have_sections) {
        uint32_t rel = 0, relsz = 0;
        for (uint32_t p = dyn_off; dyn_size && p + 8 <= dyn_off + dyn_size && r.ok(p, 8); p += 8) {
            const uint32_t tag = r.u32(p), val = r.u32(p + 4);
            if (tag == 0) break;
            if (tag == 17) rel = val;
            if (tag == 18) relsz = val;
        }
        if (auto ro = e.vaddr_to_offset(rel); ro && relsz) add_relocs(r, *ro, relsz, 0, 0, e);
    }
    return e;
}

std::optional<bool> guess_mode(const std::vector<uint8_t>& data, uint32_t offset) {
    const Reader r{data};
    if (offset & 1) return std::nullopt;
    if (offset & 2) return true;  // ARM code is word aligned
    const uint16_t hw = r.u16(offset);
    const uint32_t w = r.u32(offset);
    const bool thumb = (hw & 0xFE00) == 0xB400 || hw == 0xE92D || (hw & 0xFF80) == 0xB080 || hw == 0x4770;
    const bool arm = (w & 0xFFFF0000) == 0xE92D0000 || w == 0xE52DE004 || (w & 0xFFFFF000) == 0xE24DD000 ||
                     w == 0xE12FFF1E || (w & 0xFFFF0FFF) == 0xE1A0000D;
    if (arm && !thumb) return false;
    if (thumb && !arm) return true;
    if ((w >> 28) != 0xE) return true;  // ARM functions rarely start with a conditional instruction
    return std::nullopt;
}

std::vector<std::pair<uint32_t, bool>> jump_table_targets(const std::vector<uint8_t>& data, const ElfScan& elf,
                                                          uint32_t at, bool thumb) {
    const Reader r{data};
    std::vector<std::pair<uint32_t, bool>> out;
    constexpr uint32_t kMaxEntries = 4096;
    if (thumb && (r.u16(at) & 0xFF87) == 0x4700) return thumb_pic_table_targets(r, elf, at);
    if (thumb) {
        const uint16_t hw1 = r.u16(at), hw2 = r.u16(at + 2);
        if (hw1 != 0xE8DF || (hw2 & 0xFFE0) != 0xF000) return out;  // tbb/tbh [pc, rM]
        const bool half = hw2 & 0x10;
        const uint32_t rm = hw2 & 0xF;
        const std::optional<uint32_t> bound = thumb_cmp_bound(r, at, rm);
        if (!bound || *bound >= kMaxEntries) return out;
        const uint32_t base = at + 4;
        for (uint32_t i = 0; i <= *bound; ++i) {
            const uint32_t e = half ? r.u16(base + 2 * i) : (r.ok(base + i, 1) ? data[base + i] : 0);
            const uint32_t t = base + 2 * e;
            if (elf.in_exec(t)) out.push_back({t, true});
        }
        return out;
    }
    const uint32_t w = r.u32(at);
    const bool add_pc = (w & 0x0FFFFFF0) == 0x008FF100;  // add pc, pc, rM, lsl #2
    const bool ldr_pc = (w & 0x0FFFFFF0) == 0x079FF100;  // ldr pc, [pc, rM, lsl #2]
    if ((w & 0x0FF0FFF0) == 0x0080F000) {
        // GCC's position-independent tables, in either register order:
        //   add rT, pc, #imm ; ldr rO, [rT, rI, lsl #2] (or [rI, rT]) ; add pc, rT, rO (or rO, rT)
        // with words holding offsets from the table start, bounded by an earlier "cmp rX, #N".
        const uint32_t ra = (w >> 16) & 0xF, rc = w & 0xF;
        std::optional<uint32_t> base, bound;
        uint32_t table_reg = 16;
        bool have_ldr = false;
        for (uint32_t back = 4; back <= 64 && back <= at; back += 4) {
            const uint32_t p = r.u32(at - back);
            const uint32_t rd = (p >> 12) & 0xF;
            // ldr rd, [rn, rm{, lsl #n}] (register offset, pre-indexed, no writeback)
            if (!have_ldr && (p & 0x0F700010) == 0x07100000 && (rd == ra || rd == rc)) {
                have_ldr = true;
                table_reg = rd == ra ? rc : ra;
            }
            if (have_ldr && !base && (p & 0x0FFFF000) == (0x028F0000 | (table_reg << 12))) {
                base = at - back + 8 + arm_imm(p);
            }
            if (base && (p & 0x0FF0F000) == 0x03500000) {
                bound = arm_imm(p);
                break;
            }
        }
        if (!base || !bound || *bound >= kMaxEntries) return out;
        for (uint32_t i = 0; i <= *bound; ++i) {
            const uint32_t t = *base + r.u32(*base + 4 * i);
            if (elf.in_exec(t)) out.push_back({t, false});
        }
        return out;
    }
    if (!add_pc && !ldr_pc) return out;
    const uint32_t rm = w & 0xF;
    std::optional<uint32_t> bound;
    for (uint32_t back = 4; back <= 16 && back <= at && !bound; back += 4) {
        const uint32_t p = r.u32(at - back);
        if ((p & 0x0FFFF000) == (0x03500000 | (rm << 16))) bound = arm_imm(p);
    }
    if (!bound || *bound >= kMaxEntries) return out;
    for (uint32_t i = 0; i <= *bound; ++i) {
        const uint32_t slot = at + 8 + 4 * i;
        if (add_pc) {
            if (elf.in_exec(slot)) out.push_back({slot, false});
        } else {
            const uint32_t v = r.u32(slot);
            const auto fo = elf.vaddr_to_offset(v & ~1u);
            if (fo && elf.in_exec(*fo)) out.push_back({*fo, (v & 1) != 0});
        }
    }
    return out;
}

}  // namespace aotgen
