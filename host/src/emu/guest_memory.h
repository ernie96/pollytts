// Guest (32-bit ARM) address space. All 4 GiB are reserved in the host process once, so guest
// address A lives at host_base() + A. Pages are committed when the guest maps them and released
// when it unmaps them; CPU backends are told about changes through MemoryObserver.
//
// File mappings (map_file) are backed by the file itself where the host allows it: the file is
// mapped copy-on-write into the guest range (Windows: a placeholder reservation with file views,
// POSIX: mmap MAP_FIXED|MAP_PRIVATE), so read-only data comes from the OS page cache and is shared
// by every process and engine copy that maps the same file. Where that is not possible the bytes
// are copied in, as before, and counted in file_map_stats().
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace pemu {

constexpr uint32_t kPageSize = 0x1000;
constexpr uint32_t kPageShift = 12;
constexpr size_t kGuestPages = size_t(1) << (32 - kPageShift);

// Linux PROT_* values.
constexpr int kProtRead = 1;
constexpr int kProtWrite = 2;
constexpr int kProtExec = 4;

inline uint32_t page_floor(uint32_t a) { return a & ~(kPageSize - 1); }
inline uint64_t page_ceil(uint64_t a) { return (a + kPageSize - 1) & ~uint64_t(kPageSize - 1); }

class MemoryObserver {
public:
    virtual ~MemoryObserver() = default;
    virtual void on_map(uint32_t addr, uint32_t len, int prot, uint8_t* host) = 0;
    virtual void on_unmap(uint32_t addr, uint32_t len) = 0;
    virtual void on_protect(uint32_t addr, uint32_t len, int prot) = 0;
};

// Process-wide counts of file mappings (all GuestMemory instances).
struct FileMapStats {
    uint64_t mapped = 0;          // mappings backed by the file (fully or partly)
    uint64_t mapped_bytes = 0;    // bytes backed by the file
    uint64_t copied = 0;          // mappings copied because a file-backed mapping was impossible
    uint64_t copied_bytes = 0;    // bytes copied for those
    uint64_t edge_bytes = 0;      // bytes copied at the edges of file-backed mappings (last page
                                  // before end of file on Windows; host-page edges on POSIX)
    uint64_t write_upgrades = 0;  // read-only file pages made copy-on-write on first write (Windows)
    uint64_t discards = 0;        // MADV_DONTNEED on file pages (contents reread from the file)
};
FileMapStats file_map_stats();

class GuestMemory {
public:
    GuestMemory();
    ~GuestMemory();
    GuestMemory(const GuestMemory&) = delete;
    GuestMemory& operator=(const GuestMemory&) = delete;

    bool ok() const { return base_ != nullptr; }
    uint8_t* host_base() const { return base_; }
    void set_observer(MemoryObserver* o) { observer_ = o; }

    // Maps [addr, addr+len) as zero-filled pages, replacing anything already there.
    bool map_fixed(uint32_t addr, uint32_t len, int prot);
    // Maps [addr, page_ceil(addr+len)) from `file` at `offset` (a multiple of 4 KB), replacing
    // anything already there. Like a Linux private file mapping: the whole last page shows file
    // data up to the end of the file, bytes past the end of the file read as zero, and writes stay
    // private. The pages are left read/write (call protect() afterwards); `prot` only tells
    // whether the guest will write, so the host can start the pages copy-on-write or read-only.
    // `name` is for the log (PEMU_MAP_LOG=1).
    bool map_file(uint32_t addr, uint32_t len, int prot, std::FILE* file, uint64_t offset,
                  const std::string& name);
    // First free range of len bytes at or above hint (wraps to mmap base). Not mapped yet.
    std::optional<uint32_t> find_free(uint32_t len, uint32_t hint) const;
    // Unmaps whatever is mapped in the range (gaps are fine, like munmap).
    bool unmap(uint32_t addr, uint32_t len);
    // Changes protection; fails if any page in the range is unmapped.
    bool protect(uint32_t addr, uint32_t len, int prot);
    // MADV_DONTNEED: anonymous pages read back as zeros, file pages as the file's contents.
    bool zero(uint32_t addr, uint32_t len);
    bool is_mapped(uint32_t addr, uint32_t len) const;
    int prot_at(uint32_t addr) const;

    bool read(uint32_t addr, void* dst, size_t n) const;
    bool write(uint32_t addr, const void* src, size_t n);
    bool read_u32(uint32_t addr, uint32_t& v) const { return read(addr, &v, 4); }
    bool write_u32(uint32_t addr, uint32_t v) { return write(addr, &v, 4); }
    // Reads a NUL-terminated string; returns nullopt if unmapped or longer than max.
    std::optional<std::string> read_cstr(uint32_t addr, size_t max = 4096) const;
    // Host pointer for [addr, addr+n) if every page is mapped, else nullptr.
    uint8_t* host_ptr(uint32_t addr, size_t n) const;

    // brk: start set once after loading the executable.
    void set_brk_start(uint32_t start);
    uint32_t brk(uint32_t requested);

    uint32_t mmap_base() const { return kMmapBase; }

    // Windows: called from the process's write-fault handler. Makes the read-only file page at
    // host_addr copy-on-write and returns true if host_addr is such a page of this instance.
    bool upgrade_readonly_page(uintptr_t host_addr);

private:
    static constexpr uint32_t kMmapBase = 0x40000000;
    static constexpr uint32_t kMmapTop = 0xbe000000;  // stack lives above
    static constexpr uint32_t kBrkLimit = 0x3f000000;

    bool commit(uint32_t addr, uint32_t len);
    void decommit(uint32_t addr, uint32_t len);
    void set_pages(uint32_t addr, uint32_t len, uint8_t value);
    void set_host(uint32_t addr, uint32_t len, uint8_t value);
    bool copy_from_file(std::FILE* file, uint64_t offset, uint32_t addr, uint32_t len);
    // Maps the file-backed part [vs, ve) of a mapping; false if the host cannot.
    bool map_view(uint32_t vs, uint32_t ve, std::FILE* file, uint64_t offset, bool writable);
    void zero_file_pages(uint32_t addr, uint32_t len);

#ifdef _WIN32
    // Placeholder bookkeeping: each map holds start -> end (exclusive, 64-bit for the top page).
    struct View {
        uint64_t end = 0;
        std::shared_ptr<void> section;
        uint64_t offset = 0;
    };
    bool carve_placeholder(uint32_t addr, uint64_t end);
    bool anon_create(uint32_t addr, uint32_t len);
    void anon_release(uint32_t addr, uint64_t end);
    bool view_create(uint32_t addr, uint32_t len, void* section, uint64_t offset, unsigned long prot);
    bool view_remap(uint32_t addr, uint64_t end, const View& v, uint32_t view_start);
    void view_cut(uint32_t view_start, uint32_t addr, uint64_t end, bool refresh);
    bool copy_from_section(void* section, uint64_t offset, uint32_t addr, uint32_t len);
    bool has_private_copies(uint32_t addr, uint64_t end) const;
    void release_host(uint32_t addr, uint32_t len);
    void release_all();

    bool placeholders_ = false;  // false: one plain reservation, file mappings are copied
    int registry_slot_ = -1;     // slot in the write-fault handler's table, -1 if none
    std::map<uint32_t, uint64_t> free_;   // placeholders
    std::map<uint32_t, uint64_t> anon_;   // anonymous allocations (always fully committed)
    std::map<uint32_t, View> views_;      // file views
#else
    struct FileView {
        uint64_t end = 0;
        std::shared_ptr<int> fd;  // duplicate of the guest's descriptor
        uint64_t offset = 0;
    };
    bool anon_replace(uint32_t addr, uint32_t len, bool accessible);
    std::map<uint32_t, FileView> fviews_;  // file mappings (start -> end), trimmed on unmap
#endif

    uint8_t* base_ = nullptr;
    MemoryObserver* observer_ = nullptr;
    std::vector<uint8_t> page_prot_;  // 0 = unmapped, else (prot | 0x80)
    std::vector<uint8_t> page_host_;  // what backs each page on the host (kHost* in the .cpp)
    bool file_maps_ = false;          // file-backed mappings enabled for this instance
    uint32_t brk_start_ = 0;
    uint32_t brk_cur_ = 0;
};

}  // namespace pemu
