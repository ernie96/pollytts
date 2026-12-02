#include "guest_memory.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <mutex>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <io.h>
#include <windows.h>
#else
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace pemu {

namespace {
constexpr uint8_t kMappedFlag = 0x80;
constexpr uint64_t kReserveBytes = uint64_t(1) << 32;

// page_host_: what backs a guest page on the host.
constexpr uint8_t kHostNone = 0;      // nothing (Windows: placeholder; POSIX: PROT_NONE reserve)
constexpr uint8_t kHostAnon = 1;      // anonymous memory
constexpr uint8_t kHostFile = 2;      // private file mapping
constexpr uint8_t kHostKindMask = 0x0f;
#ifdef _WIN32
constexpr uint8_t kHostReadOnly = 0x10;  // file page still PAGE_READONLY on the host
#endif

struct Counters {
    std::atomic<uint64_t> mapped{0}, mapped_bytes{0}, copied{0}, copied_bytes{0}, edge_bytes{0},
        write_upgrades{0}, discards{0};
};
Counters g_stats;

bool env_flag(const char* name, bool fallback) {
    const char* v = std::getenv(name);
    if (!v || !*v) return fallback;
    return std::strcmp(v, "0") != 0;
}

bool log_maps() {
    static const bool on = env_flag("PEMU_MAP_LOG", false);
    return on;
}

// PEMU_FILE_MAP=0 turns file-backed mappings off (every file mapping is copied, as before).
bool file_maps_wanted() {
    static const bool on = env_flag("PEMU_FILE_MAP", true);
    return on;
}

uint64_t file_size(std::FILE* f) {
#ifdef _WIN32
    long long n = _filelengthi64(_fileno(f));
    return n < 0 ? 0 : static_cast<uint64_t>(n);
#else
    struct stat st {};
    return fstat(fileno(f), &st) == 0 && st.st_size > 0 ? static_cast<uint64_t>(st.st_size) : 0;
#endif
}

int file_seek(std::FILE* f, long long off) {
#ifdef _WIN32
    return _fseeki64(f, off, SEEK_SET);
#else
    return fseeko(f, static_cast<off_t>(off), SEEK_SET);
#endif
}

long long file_tell(std::FILE* f) {
#ifdef _WIN32
    return _ftelli64(f);
#else
    return static_cast<long long>(ftello(f));
#endif
}

#ifdef _WIN32
// The placeholder functions (Windows 10 1803 and later), looked up at run time so older systems
// fall back to copying.
using VirtualAlloc2Fn = PVOID(WINAPI*)(HANDLE, PVOID, SIZE_T, ULONG, ULONG, MEM_EXTENDED_PARAMETER*, ULONG);
using MapViewOfFile3Fn = PVOID(WINAPI*)(HANDLE, HANDLE, PVOID, ULONG64, SIZE_T, ULONG, ULONG,
                                        MEM_EXTENDED_PARAMETER*, ULONG);
using UnmapViewOfFile2Fn = BOOL(WINAPI*)(HANDLE, PVOID, ULONG);

struct PlaceholderApi {
    VirtualAlloc2Fn alloc2 = nullptr;
    MapViewOfFile3Fn map3 = nullptr;
    UnmapViewOfFile2Fn unmap2 = nullptr;
    bool ok() const { return alloc2 && map3 && unmap2; }
};

template <typename Fn>
Fn proc_address(HMODULE m, const char* name) {
    return reinterpret_cast<Fn>(reinterpret_cast<void*>(GetProcAddress(m, name)));
}

const PlaceholderApi& placeholder_api() {
    static const PlaceholderApi api = [] {
        PlaceholderApi a;
        HMODULE k = GetModuleHandleW(L"kernelbase.dll");
        if (!k) return a;
        a.alloc2 = proc_address<VirtualAlloc2Fn>(k, "VirtualAlloc2");
        a.map3 = proc_address<MapViewOfFile3Fn>(k, "MapViewOfFile3");
        a.unmap2 = proc_address<UnmapViewOfFile2Fn>(k, "UnmapViewOfFile2");
        return a;
    }();
    return api;
}

// Read-only file pages are mapped PAGE_READONLY so they cost no commit charge. The guest may still
// write to them (memory protection is not enforced, and the host writes for system calls), so a
// vectored handler turns such a page copy-on-write on its first write and retries. It runs before
// Dynarmic's and the AOT backend's own handlers.
constexpr int kSlots = 64;
std::array<std::atomic<uintptr_t>, kSlots> g_slot_base{};
std::array<std::atomic<GuestMemory*>, kSlots> g_slot_mem{};
std::mutex g_slot_mu;

LONG CALLBACK on_write_fault(EXCEPTION_POINTERS* ep) {
    const EXCEPTION_RECORD* r = ep->ExceptionRecord;
    if (r->ExceptionCode != EXCEPTION_ACCESS_VIOLATION || r->NumberParameters < 2 ||
        r->ExceptionInformation[0] != 1) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    const uintptr_t addr = r->ExceptionInformation[1];
    for (int i = 0; i < kSlots; ++i) {
        const uintptr_t b = g_slot_base[i].load(std::memory_order_acquire);
        if (!b || addr < b || addr - b >= kReserveBytes) continue;
        GuestMemory* m = g_slot_mem[i].load(std::memory_order_acquire);
        if (m && m->upgrade_readonly_page(addr)) return EXCEPTION_CONTINUE_EXECUTION;
        return EXCEPTION_CONTINUE_SEARCH;
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

int register_instance(GuestMemory* m, uint8_t* base) {
    std::lock_guard lock(g_slot_mu);
    static const bool installed = AddVectoredExceptionHandler(1, on_write_fault) != nullptr;
    if (!installed) return -1;
    for (int i = 0; i < kSlots; ++i) {
        if (g_slot_base[i].load(std::memory_order_relaxed) != 0) continue;
        g_slot_mem[i].store(m, std::memory_order_release);
        g_slot_base[i].store(reinterpret_cast<uintptr_t>(base), std::memory_order_release);
        return i;
    }
    return -1;
}

void unregister_instance(int slot) {
    if (slot < 0) return;
    std::lock_guard lock(g_slot_mu);
    g_slot_base[static_cast<size_t>(slot)].store(0, std::memory_order_release);
    g_slot_mem[static_cast<size_t>(slot)].store(nullptr, std::memory_order_release);
}
#else
uint64_t host_page_size() {
    static const uint64_t n = [] {
        long v = sysconf(_SC_PAGESIZE);
        return v > 0 ? static_cast<uint64_t>(v) : uint64_t(kPageSize);
    }();
    return n;
}
#endif

void log_mapping(const std::string& name, uint64_t offset, uint32_t len, uint64_t backed, uint64_t copied,
                 std::chrono::steady_clock::time_point t0, const char* note) {
    if (!log_maps()) return;
    const auto us =
        std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count();
    std::fprintf(stderr,
                 "pemu: map %s offset 0x%llx length 0x%x: %llu bytes from the file mapping, %llu copied, %lld us%s%s"
                 " (process totals: %llu file-backed, %llu copied, %llu write upgrades)\n",
                 name.c_str(), static_cast<unsigned long long>(offset), len, static_cast<unsigned long long>(backed),
                 static_cast<unsigned long long>(copied), static_cast<long long>(us), note ? ": " : "",
                 note ? note : "", static_cast<unsigned long long>(g_stats.mapped.load()),
                 static_cast<unsigned long long>(g_stats.copied.load()),
                 static_cast<unsigned long long>(g_stats.write_upgrades.load()));
}

// Calls fn(kind, addr, len) for each run of pages with the same backing kind.
template <typename Fn>
void for_host_runs(const std::vector<uint8_t>& host, uint32_t addr, uint32_t len, Fn fn) {
    size_t i = addr >> kPageShift;
    const size_t last = std::min(kGuestPages, size_t((uint64_t(addr) + len) >> kPageShift));
    while (i < last) {
        const uint8_t kind = host[i] & kHostKindMask;
        size_t j = i + 1;
        while (j < last && (host[j] & kHostKindMask) == kind) ++j;
        fn(kind, static_cast<uint32_t>(i << kPageShift), static_cast<uint32_t>((j - i) << kPageShift));
        i = j;
    }
}
}  // namespace

FileMapStats file_map_stats() {
    FileMapStats s;
    s.mapped = g_stats.mapped.load();
    s.mapped_bytes = g_stats.mapped_bytes.load();
    s.copied = g_stats.copied.load();
    s.copied_bytes = g_stats.copied_bytes.load();
    s.edge_bytes = g_stats.edge_bytes.load();
    s.write_upgrades = g_stats.write_upgrades.load();
    s.discards = g_stats.discards.load();
    return s;
}

GuestMemory::GuestMemory() : page_prot_(kGuestPages, 0), page_host_(kGuestPages, kHostNone) {
#ifdef _WIN32
    const PlaceholderApi& api = placeholder_api();
    if (file_maps_wanted() && api.ok()) {
        base_ = static_cast<uint8_t*>(api.alloc2(nullptr, nullptr, kReserveBytes,
                                                 MEM_RESERVE | MEM_RESERVE_PLACEHOLDER, PAGE_NOACCESS, nullptr, 0));
        if (base_) {
            placeholders_ = true;
            file_maps_ = true;
            free_[0] = kReserveBytes;
            registry_slot_ = register_instance(this, base_);
        }
    }
    if (!base_) base_ = static_cast<uint8_t*>(VirtualAlloc(nullptr, kReserveBytes, MEM_RESERVE, PAGE_NOACCESS));
#else
    void* p = mmap(nullptr, kReserveBytes, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    base_ = p == MAP_FAILED ? nullptr : static_cast<uint8_t*>(p);
    file_maps_ = base_ && file_maps_wanted();
#endif
}

GuestMemory::~GuestMemory() {
    if (!base_) return;
#ifdef _WIN32
    if (placeholders_) {
        release_all();
        return;
    }
    VirtualFree(base_, 0, MEM_RELEASE);
#else
    munmap(base_, kReserveBytes);
#endif
}

void GuestMemory::set_pages(uint32_t addr, uint32_t len, uint8_t value) {
    size_t first = addr >> kPageShift;
    size_t count = len >> kPageShift;
    std::fill_n(page_prot_.begin() + static_cast<ptrdiff_t>(first), count, value);
}

void GuestMemory::set_host(uint32_t addr, uint32_t len, uint8_t value) {
    size_t first = addr >> kPageShift;
    size_t count = len >> kPageShift;
    std::fill_n(page_host_.begin() + static_cast<ptrdiff_t>(first), count, value);
}

#ifdef _WIN32
// ---- Windows: placeholders, anonymous allocations and file views ----------------------------

bool GuestMemory::carve_placeholder(uint32_t addr, uint64_t end) {
    auto it = free_.upper_bound(addr);
    if (it == free_.begin()) return false;
    --it;
    if (it->second <= addr) return false;
    constexpr DWORD kSplit = MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER;
    if (it->first < addr) {
        const uint64_t old_end = it->second;
        if (!VirtualFree(base_ + addr, static_cast<SIZE_T>(old_end - addr), kSplit)) return false;
        it->second = addr;
        it = free_.emplace(addr, old_end).first;
    }
    auto last = it;
    int pieces = 1;
    while (last->second < end) {
        auto next = std::next(last);
        if (next == free_.end() || next->first != last->second) return false;
        last = next;
        ++pieces;
    }
    if (last->second > end) {
        const uint64_t old_end = last->second;
        if (!VirtualFree(base_ + last->first, static_cast<SIZE_T>(end - last->first), kSplit)) return false;
        last->second = end;
        free_.emplace(static_cast<uint32_t>(end), old_end);
    }
    if (pieces > 1) {
        if (!VirtualFree(base_ + addr, static_cast<SIZE_T>(end - addr), MEM_RELEASE | MEM_COALESCE_PLACEHOLDERS)) {
            return false;
        }
        free_.erase(std::next(it), std::next(last));
        it->second = end;
    }
    return true;
}

bool GuestMemory::anon_create(uint32_t addr, uint32_t len) {
    if (!carve_placeholder(addr, uint64_t(addr) + len)) return false;
    void* p = placeholder_api().alloc2(nullptr, base_ + addr, len, MEM_RESERVE | MEM_COMMIT | MEM_REPLACE_PLACEHOLDER,
                                       PAGE_READWRITE, nullptr, 0);
    if (!p) return false;
    free_.erase(addr);
    anon_[addr] = uint64_t(addr) + len;
    set_host(addr, len, kHostAnon);
    return true;
}

void GuestMemory::anon_release(uint32_t addr, uint64_t end) {
    auto it = anon_.upper_bound(addr);
    if (it != anon_.begin()) --it;
    while (it != anon_.end() && it->first < end) {
        const uint32_t s = it->first;
        const uint64_t e = it->second;
        if (e <= addr) {
            ++it;
            continue;
        }
        const uint32_t lo = std::max(s, addr);
        const uint64_t hi = std::min(e, end);
        VirtualFree(base_ + lo, static_cast<SIZE_T>(hi - lo), MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER);
        it = anon_.erase(it);
        if (s < lo) anon_[s] = lo;
        if (hi < e) it = anon_.emplace(static_cast<uint32_t>(hi), e).first;
        free_[lo] = hi;
    }
}

bool GuestMemory::view_create(uint32_t addr, uint32_t len, void* section, uint64_t offset, unsigned long prot) {
    if (!carve_placeholder(addr, uint64_t(addr) + len)) return false;
    void* p = placeholder_api().map3(section, GetCurrentProcess(), base_ + addr, offset, len, MEM_REPLACE_PLACEHOLDER,
                                     prot, nullptr, 0);
    if (!p) return false;
    free_.erase(addr);
    return true;
}

bool GuestMemory::has_private_copies(uint32_t addr, uint64_t end) const {
    for (uint64_t p = addr; p < end;) {
        MEMORY_BASIC_INFORMATION m{};
        if (!VirtualQuery(base_ + p, &m, sizeof(m))) return true;
        if (m.Protect == PAGE_READWRITE) return true;
        p = reinterpret_cast<uintptr_t>(m.BaseAddress) + m.RegionSize - reinterpret_cast<uintptr_t>(base_);
    }
    return false;
}

// Maps [addr, end) of view v again (v started at view_start), keeping each page's host protection.
bool GuestMemory::view_remap(uint32_t addr, uint64_t end, const View& v, uint32_t view_start) {
    const uint64_t offset = v.offset + (addr - view_start);
    const uint32_t len = static_cast<uint32_t>(end - addr);
    if (!view_create(addr, len, v.section.get(), offset, PAGE_READONLY)) return false;
    views_[addr] = View{end, v.section, offset};
    for (uint64_t p = addr; p < end;) {
        if (page_host_[p >> kPageShift] & kHostReadOnly) {
            p += kPageSize;
            continue;
        }
        uint64_t q = p;
        while (q < end && !(page_host_[q >> kPageShift] & kHostReadOnly)) q += kPageSize;
        DWORD old = 0;
        VirtualProtect(base_ + p, static_cast<SIZE_T>(q - p), PAGE_WRITECOPY, &old);
        p = q;
    }
    return true;
}

bool GuestMemory::copy_from_section(void* section, uint64_t offset, uint32_t addr, uint32_t len) {
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    const uint64_t gran = si.dwAllocationGranularity;
    const uint64_t start = offset / gran * gran;
    const SIZE_T span = static_cast<SIZE_T>(offset - start + len);
    void* v = MapViewOfFile(section, FILE_MAP_READ, static_cast<DWORD>(start >> 32), static_cast<DWORD>(start), span);
    if (!v) return false;
    std::memcpy(base_ + addr, static_cast<uint8_t*>(v) + (offset - start), len);
    UnmapViewOfFile(v);
    return true;
}

// Removes [addr, end) from the view starting at view_start. With refresh the range is mapped again
// from the file instead (dropping its private copies). Private copies outside it are kept.
void GuestMemory::view_cut(uint32_t view_start, uint32_t addr, uint64_t end, bool refresh) {
    const View v = views_.at(view_start);
    struct Saved {
        uint32_t addr;
        std::vector<uint8_t> bytes;
    };
    std::vector<Saved> saved;
    for (uint64_t p = view_start; p < v.end;) {
        MEMORY_BASIC_INFORMATION m{};
        if (!VirtualQuery(base_ + p, &m, sizeof(m))) break;
        const uint64_t re = std::min<uint64_t>(
            v.end, reinterpret_cast<uintptr_t>(m.BaseAddress) + m.RegionSize - reinterpret_cast<uintptr_t>(base_));
        if (m.Protect == PAGE_READWRITE) {
            for (uint64_t q = p; q < re; q += kPageSize) {
                if (q >= addr && q < end) continue;
                Saved s{static_cast<uint32_t>(q), std::vector<uint8_t>(kPageSize)};
                std::memcpy(s.bytes.data(), base_ + q, kPageSize);
                saved.push_back(std::move(s));
            }
        }
        p = re;
    }
    placeholder_api().unmap2(GetCurrentProcess(), base_ + view_start, MEM_PRESERVE_PLACEHOLDER);
    views_.erase(view_start);
    free_[view_start] = v.end;

    std::pair<uint64_t, uint64_t> pieces[2] = {{view_start, addr}, {end, v.end}};
    if (refresh) {
        pieces[0] = {view_start, v.end};
        pieces[1] = {0, 0};
    }
    for (const auto& [ps, pe] : pieces) {
        if (pe <= ps) continue;
        const auto a = static_cast<uint32_t>(ps);
        const auto n = static_cast<uint32_t>(pe - ps);
        if (view_remap(a, pe, v, view_start)) continue;
        // Should not happen; keep the contents by copying them.
        const uint8_t old_host = page_host_[a >> kPageShift];
        if (anon_create(a, n)) {
            copy_from_section(v.section.get(), v.offset + (a - view_start), a, n);
            g_stats.copied.fetch_add(1);
            g_stats.copied_bytes.fetch_add(n);
            std::fprintf(stderr, "pemu: file view could not be mapped again, copied 0x%x bytes\n", n);
        } else {
            set_host(a, n, old_host);
            std::fprintf(stderr, "pemu: file view could not be mapped again, 0x%x bytes lost\n", n);
        }
    }
    for (const Saved& s : saved) std::memcpy(base_ + s.addr, s.bytes.data(), s.bytes.size());
}

void GuestMemory::release_host(uint32_t addr, uint32_t len) {
    for_host_runs(page_host_, addr, len, [&](uint8_t kind, uint32_t a, uint32_t n) {
        const uint64_t e = uint64_t(a) + n;
        if (kind == kHostAnon) {
            anon_release(a, e);
        } else if (kind == kHostFile) {
            std::vector<uint32_t> starts;
            auto it = views_.upper_bound(a);
            if (it != views_.begin()) --it;
            for (; it != views_.end() && it->first < e; ++it) {
                if (it->second.end > a) starts.push_back(it->first);
            }
            for (uint32_t vs : starts) {
                const uint64_t ve = views_.at(vs).end;
                const uint32_t lo = std::max(vs, a);
                const uint64_t hi = std::min(ve, e);
                if (lo == vs && hi == ve) {
                    placeholder_api().unmap2(GetCurrentProcess(), base_ + vs, MEM_PRESERVE_PLACEHOLDER);
                    views_.erase(vs);
                    free_[vs] = ve;
                } else {
                    view_cut(vs, lo, hi, false);
                }
            }
        }
    });
    set_host(addr, len, kHostNone);
}

void GuestMemory::release_all() {
    unregister_instance(registry_slot_);
    for (const auto& [s, v] : views_) placeholder_api().unmap2(GetCurrentProcess(), base_ + s, MEM_PRESERVE_PLACEHOLDER);
    for (const auto& [s, e] : anon_) {
        VirtualFree(base_ + s, static_cast<SIZE_T>(e - s), MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER);
    }
    for (const auto& [s, v] : views_) free_[s] = v.end;
    for (const auto& [s, e] : anon_) free_[s] = e;
    views_.clear();
    anon_.clear();
    for (const auto& [s, e] : free_) VirtualFree(base_ + s, 0, MEM_RELEASE);
    free_.clear();
}

bool GuestMemory::upgrade_readonly_page(uintptr_t host_addr) {
    const auto b = reinterpret_cast<uintptr_t>(base_);
    if (!placeholders_ || host_addr < b || host_addr - b >= kReserveBytes) return false;
    const size_t page = (host_addr - b) >> kPageShift;
    const uint8_t h = page_host_[page];
    if ((h & kHostKindMask) != kHostFile || !(h & kHostReadOnly)) return false;
    DWORD old = 0;
    if (!VirtualProtect(base_ + (page << kPageShift), kPageSize, PAGE_WRITECOPY, &old)) return false;
    page_host_[page] = static_cast<uint8_t>(h & ~kHostReadOnly);
    g_stats.write_upgrades.fetch_add(1);
    return true;
}

bool GuestMemory::map_view(uint32_t vs, uint32_t ve, std::FILE* file, uint64_t offset, bool writable) {
    const auto fh = reinterpret_cast<HANDLE>(_get_osfhandle(_fileno(file)));
    if (fh == INVALID_HANDLE_VALUE) return false;
    HANDLE sec = CreateFileMappingW(fh, nullptr, PAGE_READONLY, 0, 0, nullptr);
    if (!sec) return false;
    std::shared_ptr<void> section(sec, [](void* h) { CloseHandle(h); });
    const bool read_only = !writable && registry_slot_ >= 0;
    if (!view_create(vs, ve - vs, sec, offset, read_only ? PAGE_READONLY : PAGE_WRITECOPY)) return false;
    views_[vs] = View{ve, std::move(section), offset};
    set_host(vs, ve - vs, static_cast<uint8_t>(kHostFile | (read_only ? kHostReadOnly : 0)));
    return true;
}

void GuestMemory::zero_file_pages(uint32_t addr, uint32_t len) {
    const uint64_t e = uint64_t(addr) + len;
    std::vector<uint32_t> starts;
    auto it = views_.upper_bound(addr);
    if (it != views_.begin()) --it;
    for (; it != views_.end() && it->first < e; ++it) {
        if (it->second.end > addr) starts.push_back(it->first);
    }
    for (uint32_t vs : starts) {
        const uint32_t lo = std::max(vs, addr);
        const uint64_t hi = std::min(views_.at(vs).end, e);
        if (has_private_copies(lo, hi)) view_cut(vs, lo, hi, true);
    }
    g_stats.discards.fetch_add(1);
}

bool GuestMemory::commit(uint32_t addr, uint32_t len) {
    if (placeholders_) return anon_create(addr, len);
    if (!VirtualAlloc(base_ + addr, len, MEM_COMMIT, PAGE_READWRITE)) return false;
    set_host(addr, len, kHostAnon);
    return true;
}

void GuestMemory::decommit(uint32_t addr, uint32_t len) {
    if (placeholders_) {
        release_host(addr, len);
        return;
    }
    VirtualFree(base_ + addr, len, MEM_DECOMMIT);
    set_host(addr, len, kHostNone);
}

#else
// ---- POSIX: one PROT_NONE reservation; files mapped over it with MAP_FIXED ------------------

// Only mmap, mprotect and munmap are used, so this builds and behaves the same on Linux, Android
// and Darwin (where MADV_DONTNEED does not zero anonymous pages or reread file pages).

bool GuestMemory::upgrade_readonly_page(uintptr_t) { return false; }

// Replaces [addr, addr+len) with fresh anonymous pages (zero-filled), PROT_NONE or read/write.
bool GuestMemory::anon_replace(uint32_t addr, uint32_t len, bool accessible) {
    void* p = mmap(base_ + addr, len, accessible ? PROT_READ | PROT_WRITE : PROT_NONE,
                   MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED, -1, 0);
    return p != MAP_FAILED;
}

bool GuestMemory::map_view(uint32_t vs, uint32_t ve, std::FILE* file, uint64_t offset, bool) {
    // A duplicate descriptor keeps the file for MADV_DONTNEED after the guest closes its own.
    const int fd = dup(fileno(file));
    if (fd < 0) return false;
    std::shared_ptr<int> owned(new int(fd), [](int* p) {
        close(*p);
        delete p;
    });
    // Host pages stay writable: writes go to private copies, as with the copied pages before.
    void* p = mmap(base_ + vs, ve - vs, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_FIXED, fd,
                   static_cast<off_t>(offset));
    if (p == MAP_FAILED) {
        anon_replace(vs, ve - vs, false);  // the range may have lost its reservation
        return false;
    }
    fviews_[vs] = FileView{ve, std::move(owned), offset};
    set_host(vs, ve - vs, kHostFile);
    return true;
}

void GuestMemory::zero_file_pages(uint32_t addr, uint32_t len) {
    // Map the file range again: private copies are dropped and the file's contents come back.
    const uint64_t e = uint64_t(addr) + len;
    auto it = fviews_.upper_bound(addr);
    if (it != fviews_.begin()) --it;
    for (; it != fviews_.end() && it->first < e; ++it) {
        const uint32_t lo = std::max(it->first, addr);
        const uint64_t hi = std::min(it->second.end, e);
        if (hi <= lo) continue;
        mmap(base_ + lo, static_cast<size_t>(hi - lo), PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_FIXED,
             *it->second.fd, static_cast<off_t>(it->second.offset + (lo - it->first)));
    }
    g_stats.discards.fetch_add(1);
}

bool GuestMemory::commit(uint32_t addr, uint32_t len) {
    if (!anon_replace(addr, len, true)) return false;
    set_host(addr, len, kHostAnon);
    return true;
}

void GuestMemory::decommit(uint32_t addr, uint32_t len) {
    const uint64_t e = uint64_t(addr) + len;
    auto it = fviews_.upper_bound(addr);
    if (it != fviews_.begin()) --it;
    while (it != fviews_.end() && it->first < e) {
        const uint32_t s = it->first;
        const FileView v = it->second;
        if (v.end <= addr) {
            ++it;
            continue;
        }
        it = fviews_.erase(it);
        if (s < addr) fviews_[s] = FileView{addr, v.fd, v.offset};
        if (v.end > e) it = fviews_.emplace(static_cast<uint32_t>(e), FileView{v.end, v.fd, v.offset + (e - s)}).first;
    }
    anon_replace(addr, len, false);
    set_host(addr, len, kHostNone);
}
#endif

bool GuestMemory::is_mapped(uint32_t addr, uint32_t len) const {
    size_t first = addr >> kPageShift;
    size_t last = page_ceil(uint64_t(addr) + len) >> kPageShift;
    if (last == first) last = first + 1;
    for (size_t i = first; i < last && i < kGuestPages; ++i) {
        if (page_prot_[i] == 0) return false;
    }
    return last <= kGuestPages;
}

int GuestMemory::prot_at(uint32_t addr) const {
    uint8_t p = page_prot_[addr >> kPageShift];
    return p ? (p & 7) : -1;
}

uint8_t* GuestMemory::host_ptr(uint32_t addr, size_t n) const {
    if (n == 0) return base_ + addr;
    if (uint64_t(addr) + n > kReserveBytes || !is_mapped(addr, static_cast<uint32_t>(n))) return nullptr;
    return base_ + addr;
}

bool GuestMemory::unmap(uint32_t addr, uint32_t len) {
    if (len == 0) return true;
    size_t first = addr >> kPageShift;
    size_t last = std::min(kGuestPages, size_t(page_ceil(uint64_t(addr) + len) >> kPageShift));
    size_t i = first;
    while (i < last) {
        if (page_prot_[i] == 0) {
            ++i;
            continue;
        }
        size_t run = i;
        while (run < last && page_prot_[run] != 0) ++run;
        uint32_t a = static_cast<uint32_t>(i << kPageShift);
        uint32_t n = static_cast<uint32_t>((run - i) << kPageShift);
        if (observer_) observer_->on_unmap(a, n);
        decommit(a, n);
        set_pages(a, n, 0);
        i = run;
    }
    return true;
}

bool GuestMemory::map_fixed(uint32_t addr, uint32_t len, int prot) {
    if (len == 0 || (addr & (kPageSize - 1)) || (len & (kPageSize - 1))) return false;
    if (uint64_t(addr) + len > kReserveBytes) return false;
    unmap(addr, len);
    if (!commit(addr, len)) return false;
    set_pages(addr, len, static_cast<uint8_t>(kMappedFlag | (prot & 7)));
    if (observer_) observer_->on_map(addr, len, prot, base_ + addr);
    return true;
}

bool GuestMemory::copy_from_file(std::FILE* file, uint64_t offset, uint32_t addr, uint32_t len) {
    const long long saved = file_tell(file);
    bool ok = file_seek(file, static_cast<long long>(offset)) == 0;
    size_t done = 0;
    while (ok && done < len) {
        size_t got = std::fread(base_ + addr + done, 1, len - done, file);
        if (got == 0) break;
        done += got;
    }
    file_seek(file, saved);
    return ok && done == len;
}

bool GuestMemory::map_file(uint32_t addr, uint32_t len, int prot, std::FILE* file, uint64_t offset,
                           const std::string& name) {
    if (len == 0 || (addr & (kPageSize - 1)) || !file) return false;
    const auto t0 = std::chrono::steady_clock::now();
    const auto size = static_cast<uint32_t>(page_ceil(len));
    if (uint64_t(addr) + size > kReserveBytes) return false;
    unmap(addr, size);

    const uint64_t fsize = file_size(file);
    const uint64_t avail = offset < fsize ? fsize - offset : 0;
    const auto data = static_cast<uint32_t>(std::min<uint64_t>(size, avail));  // file bytes shown

    // The part that can come straight from the file: whole host pages that lie inside the file.
    uint64_t vs = addr, ve = addr;
    const char* why = nullptr;
    if (!file_maps_) {
        why = "file-backed mappings are off";
    } else if (data > 0) {
#ifdef _WIN32
        // Views cannot extend past the end of the file, so a last partial page is copied.
        ve = addr + page_floor(data);
        if (ve == vs) why = "less than one page of file data";
#else
        const uint64_t hp = host_page_size();
        if ((uint64_t(addr) + hp - offset % hp) % hp != 0) {
            why = "guest address and file offset differ modulo the host page size";
        } else {
            vs = (uint64_t(addr) + hp - 1) / hp * hp;
            ve = std::min((uint64_t(addr) + size) / hp * hp, (uint64_t(addr) + avail + hp - 1) / hp * hp);
            if (ve <= vs) {
                ve = vs = addr;
                why = "no whole host page inside the mapping";
            }
        }
#endif
    }
    bool viewed = false;
    if (ve > vs) {
        const auto a = static_cast<uint32_t>(vs);
        viewed = map_view(a, static_cast<uint32_t>(ve), file, offset + (a - addr), (prot & kProtWrite) != 0);
        if (!viewed) why = "the host refused the file mapping";
    }
    if (!viewed) vs = ve = addr;

    // Everything else is anonymous memory with the file bytes copied in.
    const uint64_t end = uint64_t(addr) + size;
    bool ok = true;
    if (vs > addr) ok = commit(addr, static_cast<uint32_t>(vs - addr));
    if (ok && end > ve) ok = commit(static_cast<uint32_t>(ve), static_cast<uint32_t>(end - ve));
    if (!ok) {
        decommit(addr, size);
        return false;
    }
    uint64_t copied = 0;
    const uint64_t data_end = uint64_t(addr) + data;
    if (vs > addr && data > 0) {
        const auto n = static_cast<uint32_t>(std::min<uint64_t>(vs, data_end) - addr);
        copy_from_file(file, offset, addr, n);
        copied += n;
    }
    if (data_end > ve) {
        const auto n = static_cast<uint32_t>(data_end - ve);
        copy_from_file(file, offset + (ve - addr), static_cast<uint32_t>(ve), n);
        copied += n;
    }

    if (viewed) {
        g_stats.mapped.fetch_add(1);
        g_stats.mapped_bytes.fetch_add(ve - vs);
        g_stats.edge_bytes.fetch_add(copied);
        log_mapping(name, offset, len, ve - vs, copied, t0, nullptr);
    } else if (data > 0) {
        g_stats.copied.fetch_add(1);
        g_stats.copied_bytes.fetch_add(copied);
        log_mapping(name, offset, len, 0, copied, t0, why);
    } else {
        log_mapping(name, offset, len, 0, 0, t0, "past the end of the file");
    }

    set_pages(addr, size, static_cast<uint8_t>(kMappedFlag | kProtRead | kProtWrite));
    if (observer_) observer_->on_map(addr, size, kProtRead | kProtWrite, base_ + addr);
    return true;
}

bool GuestMemory::protect(uint32_t addr, uint32_t len, int prot) {
    if (len == 0) return true;
    len = static_cast<uint32_t>(page_ceil(len));
    if (!is_mapped(addr, len)) return false;
    set_pages(addr, len, static_cast<uint8_t>(kMappedFlag | (prot & 7)));
    if (observer_) observer_->on_protect(addr, len, prot);
    return true;
}

bool GuestMemory::zero(uint32_t addr, uint32_t len) {
    len = static_cast<uint32_t>(page_ceil(len));
    if (!is_mapped(addr, len)) return false;
    // Anonymous pages: decommit + commit hands them back to the OS and returns fresh zero pages,
    // without touching the backend's view of the mapping (the host addresses stay the same).
    bool ok = true;
    for_host_runs(page_host_, addr, len, [&](uint8_t kind, uint32_t a, uint32_t n) {
        if (kind == kHostFile) {
            zero_file_pages(a, n);
            return;
        }
#ifdef _WIN32
        if (placeholders_) {
            const uint64_t e = uint64_t(a) + n;
            auto it = anon_.upper_bound(a);
            if (it != anon_.begin()) --it;
            for (; it != anon_.end() && it->first < e; ++it) {
                const uint32_t lo = std::max(it->first, a);
                const uint64_t hi = std::min(it->second, e);
                if (hi <= lo) continue;
                VirtualFree(base_ + lo, static_cast<SIZE_T>(hi - lo), MEM_DECOMMIT);
                ok = VirtualAlloc(base_ + lo, static_cast<SIZE_T>(hi - lo), MEM_COMMIT, PAGE_READWRITE) && ok;
            }
            return;
        }
        VirtualFree(base_ + a, n, MEM_DECOMMIT);
        ok = VirtualAlloc(base_ + a, n, MEM_COMMIT, PAGE_READWRITE) && ok;
#else
        ok = anon_replace(a, n, true) && ok;
#endif
    });
    return ok;
}

std::optional<uint32_t> GuestMemory::find_free(uint32_t len, uint32_t hint) const {
    const size_t need = std::max<size_t>(1, page_ceil(len) >> kPageShift);
    auto scan = [&](size_t from, size_t to) -> std::optional<uint32_t> {
        size_t run = 0;
        for (size_t i = from; i < to; ++i) {
            run = page_prot_[i] == 0 ? run + 1 : 0;
            if (run == need) return static_cast<uint32_t>((i + 1 - need) << kPageShift);
        }
        return std::nullopt;
    };
    const size_t base = kMmapBase >> kPageShift;
    const size_t top = kMmapTop >> kPageShift;
    size_t start = std::clamp<size_t>(page_floor(hint) >> kPageShift, base, top);
    if (auto r = scan(start, top)) return r;
    return scan(base, top);
}

bool GuestMemory::read(uint32_t addr, void* dst, size_t n) const {
    if (n == 0) return true;
    const uint8_t* src = host_ptr(addr, n);
    if (!src) return false;
    std::memcpy(dst, src, n);
    return true;
}

bool GuestMemory::write(uint32_t addr, const void* src, size_t n) {
    if (n == 0) return true;
    uint8_t* dst = host_ptr(addr, n);
    if (!dst) return false;
    std::memcpy(dst, src, n);
    return true;
}

std::optional<std::string> GuestMemory::read_cstr(uint32_t addr, size_t max) const {
    std::string out;
    while (out.size() < max) {
        if (page_prot_[addr >> kPageShift] == 0) return std::nullopt;
        size_t chunk = kPageSize - (addr & (kPageSize - 1));
        const char* p = reinterpret_cast<const char*>(base_ + addr);
        const void* nul = std::memchr(p, 0, chunk);
        if (nul) {
            out.append(p, static_cast<const char*>(nul) - p);
            return out.size() <= max ? std::optional<std::string>(out) : std::nullopt;
        }
        out.append(p, chunk);
        addr += static_cast<uint32_t>(chunk);
        if (addr == 0) return std::nullopt;  // wrapped
    }
    return std::nullopt;
}

void GuestMemory::set_brk_start(uint32_t start) {
    brk_start_ = static_cast<uint32_t>(page_ceil(start));
    brk_cur_ = brk_start_;
}

uint32_t GuestMemory::brk(uint32_t requested) {
    if (requested == 0 || requested < brk_start_ || requested >= kBrkLimit) return brk_cur_;
    uint32_t old_top = static_cast<uint32_t>(page_ceil(brk_cur_));
    uint32_t new_top = static_cast<uint32_t>(page_ceil(requested));
    if (new_top > old_top) {
        for (uint32_t p = old_top; p < new_top; p += kPageSize) {
            if (page_prot_[p >> kPageShift] != 0) return brk_cur_;  // would collide
        }
        if (!map_fixed(old_top, new_top - old_top, kProtRead | kProtWrite)) return brk_cur_;
    } else if (new_top < old_top) {
        unmap(new_top, old_top - new_top);
    }
    brk_cur_ = requested;
    return brk_cur_;
}

}  // namespace pemu
