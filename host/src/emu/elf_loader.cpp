#include "elf_loader.h"

#include <algorithm>
#include <cstring>
#include <fstream>
#include <vector>

namespace pemu {

namespace {

#pragma pack(push, 1)
struct Elf32Ehdr {
    unsigned char ident[16];
    uint16_t type;
    uint16_t machine;
    uint32_t version;
    uint32_t entry;
    uint32_t phoff;
    uint32_t shoff;
    uint32_t flags;
    uint16_t ehsize;
    uint16_t phentsize;
    uint16_t phnum;
    uint16_t shentsize;
    uint16_t shnum;
    uint16_t shstrndx;
};
struct Elf32Phdr {
    uint32_t type;
    uint32_t offset;
    uint32_t vaddr;
    uint32_t paddr;
    uint32_t filesz;
    uint32_t memsz;
    uint32_t flags;
    uint32_t align;
};
#pragma pack(pop)

constexpr uint16_t kEtExec = 2;
constexpr uint16_t kEtDyn = 3;
constexpr uint16_t kEmArm = 40;
constexpr uint32_t kPtLoad = 1;
constexpr uint32_t kPtInterp = 3;
constexpr uint32_t kPtPhdr = 6;
constexpr uint32_t kPfX = 1;
constexpr uint32_t kPfW = 2;
constexpr uint32_t kPfR = 4;

int seg_prot(uint32_t flags) {
    int p = 0;
    if (flags & kPfR) p |= kProtRead;
    if (flags & kPfW) p |= kProtWrite;
    if (flags & kPfX) p |= kProtExec;
    return p;
}

}  // namespace

std::optional<LoadedElf> load_elf(GuestMemory& mem, const std::filesystem::path& host_path,
                                  uint32_t base_hint, std::string& error) {
    std::ifstream f(host_path, std::ios::binary);
    if (!f) {
        error = "cannot open " + host_path.string();
        return std::nullopt;
    }
    std::vector<char> data((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    if (data.size() < sizeof(Elf32Ehdr)) {
        error = "too small for ELF: " + host_path.string();
        return std::nullopt;
    }
    Elf32Ehdr eh;
    std::memcpy(&eh, data.data(), sizeof(eh));
    if (std::memcmp(eh.ident, "\x7f" "ELF", 4) != 0 || eh.ident[4] != 1 || eh.machine != kEmArm ||
        (eh.type != kEtExec && eh.type != kEtDyn)) {
        error = "not a 32-bit ARM executable or shared object: " + host_path.string();
        return std::nullopt;
    }
    if (eh.phentsize != sizeof(Elf32Phdr) ||
        uint64_t(eh.phoff) + uint64_t(eh.phnum) * sizeof(Elf32Phdr) > data.size()) {
        error = "bad program headers: " + host_path.string();
        return std::nullopt;
    }
    std::vector<Elf32Phdr> ph(eh.phnum);
    std::memcpy(ph.data(), data.data() + eh.phoff, eh.phnum * sizeof(Elf32Phdr));

    uint32_t lo = UINT32_MAX;
    uint64_t hi = 0;
    for (const auto& p : ph) {
        if (p.type != kPtLoad) continue;
        lo = std::min(lo, page_floor(p.vaddr));
        hi = std::max<uint64_t>(hi, page_ceil(uint64_t(p.vaddr) + p.memsz));
    }
    if (lo == UINT32_MAX) {
        error = "no PT_LOAD segments: " + host_path.string();
        return std::nullopt;
    }

    LoadedElf out;
    const uint32_t span = static_cast<uint32_t>(hi - lo);
    if (eh.type == kEtDyn && base_hint != 0 && base_hint < mem.mmap_base()) {
        // Main executable: placed low like the kernel does, leaving room for brk above it.
        out.load_bias = page_floor(base_hint) - lo;
    } else if (eh.type == kEtDyn) {
        auto at = mem.find_free(span, base_hint);
        if (!at) {
            error = "no room in guest memory for " + host_path.string();
            return std::nullopt;
        }
        out.load_bias = *at - lo;
    }

    // Map the whole span read/write first so segments sharing a page can both be written,
    // then apply each segment's protection (pages shared by two segments get the union).
    if (!mem.map_fixed(out.load_bias + lo, span, kProtRead | kProtWrite)) {
        error = "cannot map " + host_path.string();
        return std::nullopt;
    }
    std::vector<int> page_prot(span >> kPageShift, 0);
    for (const auto& p : ph) {
        if (p.type != kPtLoad) continue;
        if (uint64_t(p.offset) + p.filesz > data.size()) {
            error = "segment past end of file: " + host_path.string();
            return std::nullopt;
        }
        if (!mem.write(out.load_bias + p.vaddr, data.data() + p.offset, p.filesz)) {
            error = "cannot write segment of " + host_path.string();
            return std::nullopt;
        }
        uint32_t first = (page_floor(p.vaddr) - lo) >> kPageShift;
        uint32_t last = static_cast<uint32_t>((page_ceil(uint64_t(p.vaddr) + p.memsz) - lo) >> kPageShift);
        for (uint32_t i = first; i < last; ++i) page_prot[i] |= seg_prot(p.flags);
    }
    for (uint32_t i = 0; i < page_prot.size();) {
        uint32_t j = i;
        while (j < page_prot.size() && page_prot[j] == page_prot[i]) ++j;
        mem.protect(out.load_bias + lo + (i << kPageShift), (j - i) << kPageShift, page_prot[i]);
        i = j;
    }

    out.entry = out.load_bias + eh.entry;
    out.phnum = eh.phnum;
    out.phent = eh.phentsize;
    out.end = static_cast<uint32_t>(out.load_bias + hi);
    for (const auto& p : ph) {
        if (p.type == kPtPhdr) out.phdr = out.load_bias + p.vaddr;
        if (p.type == kPtLoad && (p.flags & kPfX) && p.filesz > 0) {
            out.exec_segments.push_back({out.load_bias + p.vaddr, p.filesz, p.offset});
        }
        if (p.type == kPtInterp && uint64_t(p.offset) + p.filesz <= data.size()) {
            out.interp.assign(data.data() + p.offset, strnlen(data.data() + p.offset, p.filesz));
        }
    }
    if (out.phdr == 0) {
        // No PT_PHDR: the headers sit inside the first PT_LOAD that covers phoff.
        for (const auto& p : ph) {
            if (p.type == kPtLoad && eh.phoff >= p.offset && eh.phoff < p.offset + p.filesz) {
                out.phdr = out.load_bias + p.vaddr + (eh.phoff - p.offset);
                break;
            }
        }
    }
    return out;
}

}  // namespace pemu
