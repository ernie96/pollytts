// File, directory, stdio and memory-mapping system calls.
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <random>
#include <vector>

#include "coverage.h"
#include "process.h"
#include "syscall_numbers.h"

namespace pemu {

namespace {

constexpr int32_t kAtFdCwd = -100;
constexpr uint32_t kAtEmptyPath = 0x1000;

constexpr uint32_t kMapShared = 0x01, kMapFixed = 0x10, kMapAnonymous = 0x20,
                   kMapFixedNoReplace = 0x100000;
constexpr uint32_t kMremapMayMove = 1;

constexpr int kSeekSet = 0, kSeekCur = 1;  // otherwise SEEK_END (2)

constexpr uint16_t kPollIn = 0x1, kPollOut = 0x4, kPollHup = 0x10, kPollNval = 0x20;

constexpr uint32_t kTcgets = 0x5401, kFionbio = 0x5421, kRndGetEntCnt = 0x80045200;
constexpr uint32_t kFDupFd = 0, kFGetFd = 1, kFSetFd = 2, kFGetFl = 3, kFSetFl = 4,
                   kFDupFdCloexec = 1030;

constexpr uint32_t kStatxBasicStats = 0x7ff;
constexpr size_t kMaxIo = 16 * 1024 * 1024;

// 64-bit file positions (MSVC names on Windows, fseeko/ftello elsewhere).
int file_seek(std::FILE* f, long long off, int whence) {
#ifdef _WIN32
    return _fseeki64(f, off, whence);
#else
    return fseeko(f, static_cast<off_t>(off), whence);
#endif
}

long long file_tell(std::FILE* f) {
#ifdef _WIN32
    return _ftelli64(f);
#else
    return static_cast<long long>(ftello(f));
#endif
}

}  // namespace

std::string Process::guest_path(int dirfd, const std::string& p) const {
    if (!p.empty() && p[0] == '/') return Vfs::normalize("/", p);
    if (dirfd == kAtFdCwd) return Vfs::normalize(cwd_, p);
    OpenFile* f = vfs_->get(dirfd);
    return Vfs::normalize(f ? f->guest_path : cwd_, p);
}

int64_t Process::do_read(int fd, uint32_t buf, uint32_t count, bool may_block) {
    OpenFile* f = vfs_->get(fd);
    if (!f) return -err::kBadF;
    count = std::min<uint32_t>(count, static_cast<uint32_t>(kMaxIo));
    std::vector<uint8_t> tmp(count);
    size_t n = 0;
    switch (f->kind) {
        case FdKind::Stdin:
            n = cfg_.stdin_channel->try_read(tmp.data(), count);
            if (n == 0 && count > 0 && !cfg_.stdin_channel->closed()) {
                if (!may_block) return -err::kAgain;
                current_->io_buf = buf;
                current_->io_count = count;
                block_current(ThreadState::ReadWait, std::nullopt, 0);
                return 0;
            }
            break;
        case FdKind::HostFile:
            n = std::fread(tmp.data(), 1, count, f->file);
            break;
        case FdKind::Memory: {
            size_t avail = f->pos < f->memory.size() ? f->memory.size() - f->pos : 0;
            n = std::min<size_t>(avail, count);
            std::memcpy(tmp.data(), f->memory.data() + f->pos, n);
            f->pos += n;
            break;
        }
        case FdKind::Random: {
            std::random_device rd;
            for (auto& b : tmp) b = static_cast<uint8_t>(rd());
            n = count;
            break;
        }
        case FdKind::Directory:
            return -err::kIsDir;
        default:
            n = 0;
    }
    if (!mem_->write(buf, tmp.data(), n)) return -err::kFault;
    return static_cast<int64_t>(n);
}

int64_t Process::do_write(int fd, uint32_t buf, uint32_t count) {
    OpenFile* f = vfs_->get(fd);
    if (!f) return -err::kBadF;
    count = std::min<uint32_t>(count, static_cast<uint32_t>(kMaxIo));
    std::vector<uint8_t> tmp(count);
    if (!mem_->read(buf, tmp.data(), count)) return -err::kFault;
    switch (f->kind) {
        case FdKind::Stdout:
            if (cfg_.on_stdout) cfg_.on_stdout(tmp.data(), count);
            return count;
        case FdKind::Stderr:
            if (cfg_.on_stderr) cfg_.on_stderr(tmp.data(), count);
            return count;
        case FdKind::HostFile:
            if (f->append) file_seek(f->file, 0, SEEK_END);
            return static_cast<int64_t>(std::fwrite(tmp.data(), 1, count, f->file));
        case FdKind::Null:
            return count;
        default:
            return -err::kBadF;
    }
}

int Process::poll_ready(uint32_t fds, uint32_t nfds, bool write_back) {
    int ready = 0;
    for (uint32_t i = 0; i < nfds; ++i) {
        int32_t fd = 0;
        uint16_t events = 0, revents = 0;
        uint32_t at = fds + i * 8;
        if (!mem_->read(at, &fd, 4) || !mem_->read(at + 4, &events, 2)) return -err::kFault;
        if (fd < 0) {
            revents = 0;
        } else if (OpenFile* f = vfs_->get(fd); !f) {
            revents = kPollNval;
        } else if (f->kind == FdKind::Stdin) {
            if (cfg_.stdin_channel->readable()) revents = kPollIn;
            if (cfg_.stdin_channel->closed()) revents |= kPollHup;
            revents &= static_cast<uint16_t>(events | kPollHup);
        } else {
            revents = events & (kPollIn | kPollOut);
        }
        if (revents) ++ready;
        if (write_back) mem_->write(at + 6, &revents, 2);
    }
    return ready;
}

int64_t Process::do_ppoll(uint32_t fds, uint32_t nfds, std::optional<Clock::time_point> deadline) {
    int ready = poll_ready(fds, nfds, true);
    if (ready != 0) return ready;
    if (deadline && *deadline <= Clock::now()) return 0;
    current_->io_buf = fds;
    current_->io_count = nfds;
    block_current(ThreadState::PollWait, deadline, 0);
    return 0;
}

int64_t Process::write_stat64(uint32_t addr, const GuestStat& st) {
    // struct stat64 for ARM EABI (104 bytes).
    uint8_t b[104] = {};
    auto put32 = [&](size_t off, uint32_t v) { std::memcpy(b + off, &v, 4); };
    auto put64 = [&](size_t off, uint64_t v) { std::memcpy(b + off, &v, 8); };
    put64(0, 0x801);                                   // st_dev
    put32(12, static_cast<uint32_t>(st.ino));          // __st_ino
    put32(16, st.mode);
    put32(20, 1);                                      // st_nlink
    put32(24, 1000);
    put32(28, 1000);
    put64(48, st.size);
    put32(56, 4096);                                   // st_blksize
    put64(64, (st.size + 511) / 512);                  // st_blocks
    for (size_t off : {72u, 80u, 88u}) put32(off, static_cast<uint32_t>(st.mtime));
    put64(96, st.ino);
    return mem_->write(addr, b, sizeof(b)) ? 0 : -err::kFault;
}

int64_t Process::write_statx(uint32_t addr, const GuestStat& st) {
    uint8_t b[256] = {};
    auto put16 = [&](size_t off, uint16_t v) { std::memcpy(b + off, &v, 2); };
    auto put32 = [&](size_t off, uint32_t v) { std::memcpy(b + off, &v, 4); };
    auto put64 = [&](size_t off, uint64_t v) { std::memcpy(b + off, &v, 8); };
    put32(0, kStatxBasicStats);
    put32(4, 4096);
    put32(16, 1);
    put32(20, 1000);
    put32(24, 1000);
    put16(28, static_cast<uint16_t>(st.mode));
    put64(32, st.ino);
    put64(40, st.size);
    put64(48, (st.size + 511) / 512);
    for (size_t off : {64u, 80u, 96u, 112u}) put64(off, static_cast<uint64_t>(st.mtime));
    put32(136, 8);   // dev major
    put32(140, 1);   // dev minor
    return mem_->write(addr, b, sizeof(b)) ? 0 : -err::kFault;
}

int64_t Process::do_mmap(uint32_t addr, uint32_t len, int prot, int flags, int fd, uint64_t offset) {
    if (len == 0) return -err::kInval;
    const uint32_t size = static_cast<uint32_t>(page_ceil(len));
    uint32_t at = 0;
    if (flags & (kMapFixed | kMapFixedNoReplace)) {
        if (addr & (kPageSize - 1)) return -err::kInval;
        if ((flags & kMapFixedNoReplace) && !(flags & kMapFixed) && mem_->is_mapped(addr, size)) {
            return -err::kExist;
        }
        at = addr;
    } else {
        auto free_at = mem_->find_free(size, addr ? addr : mem_->mmap_base());
        if (!free_at) return -err::kNoMem;
        at = *free_at;
    }
    // Map writable (the host side of file pages starts copy-on-write or read-only), then apply the
    // requested protection.
    if (flags & kMapAnonymous) {
        if (!mem_->map_fixed(at, size, kProtRead | kProtWrite)) return -err::kNoMem;
    } else {
        OpenFile* f = vfs_->get(fd);
        if (!f || f->kind != FdKind::HostFile) return -err::kBadF;
        if (flags & kMapShared && (prot & kProtWrite)) {
            std::fprintf(stderr, "pemu: writable shared file mapping is treated as private\n");
        }
        // Backed by the file where the host allows it, otherwise read in (GuestMemory decides).
        if (!mem_->map_file(at, len, prot, f->file, offset, f->guest_path)) return -err::kNoMem;
        if (prot & kProtExec) {
            coverage::record_map(at, len, offset, f->guest_path);
            cpu_->on_exec_map(at, len, offset, f->guest_path);
        }
    }
    mem_->protect(at, size, prot);
    return at;
}

int64_t Process::sys_mem(uint32_t nr, const uint32_t a[7], bool& handled) {
    handled = true;
    switch (nr) {
        case sysno::kMmap2:
            return do_mmap(a[0], a[1], static_cast<int>(a[2]), static_cast<int>(a[3]),
                           static_cast<int>(a[4]), uint64_t(a[5]) << 12);
        case sysno::kMunmap:
            if (a[0] & (kPageSize - 1)) return -err::kInval;
            return mem_->unmap(a[0], static_cast<uint32_t>(page_ceil(a[1]))) ? 0 : -err::kInval;
        case sysno::kMprotect:
            return mem_->protect(a[0], a[1], static_cast<int>(a[2])) ? 0 : -err::kNoMem;
        case sysno::kBrk:
            return mem_->brk(a[0]);
        case sysno::kMadvise: {
            // Allocators (Bionic's jemalloc, scudo) rely on MADV_DONTNEED reading back as zeros.
            constexpr uint32_t kMadvDontNeed = 4;
            if (a[2] != kMadvDontNeed) return 0;
            uint32_t len = static_cast<uint32_t>(page_ceil(a[1]));
            if (!mem_->is_mapped(a[0], len)) return -err::kNoMem;
            return mem_->zero(a[0], len) ? 0 : -err::kNoMem;
        }
        case sysno::kMremap: {
            uint32_t old_addr = a[0];
            uint32_t old_size = static_cast<uint32_t>(page_ceil(a[1]));
            uint32_t new_size = static_cast<uint32_t>(page_ceil(a[2]));
            if (new_size <= old_size) {
                mem_->unmap(old_addr + new_size, old_size - new_size);
                return old_addr;
            }
            if (!mem_->is_mapped(old_addr + old_size, new_size - old_size) &&
                !mem_->is_mapped(old_addr + old_size, kPageSize)) {
                bool free_tail = true;
                for (uint32_t p = old_addr + old_size; p < old_addr + new_size; p += kPageSize) {
                    if (mem_->is_mapped(p, kPageSize)) free_tail = false;
                }
                if (free_tail && mem_->map_fixed(old_addr + old_size, new_size - old_size,
                                                 kProtRead | kProtWrite)) {
                    return old_addr;
                }
            }
            if (!(a[3] & kMremapMayMove)) return -err::kNoMem;
            auto dst = mem_->find_free(new_size, mem_->mmap_base());
            if (!dst || !mem_->map_fixed(*dst, new_size, kProtRead | kProtWrite)) return -err::kNoMem;
            std::vector<uint8_t> tmp(old_size);
            mem_->read(old_addr, tmp.data(), old_size);
            mem_->write(*dst, tmp.data(), old_size);
            mem_->unmap(old_addr, old_size);
            return *dst;
        }
        case sysno::kSysinfo: {
            uint32_t info[16] = {};
            info[0] = 1000;               // uptime
            info[4] = 2048u << 20;        // totalram
            info[5] = 1024u << 20;        // freeram
            info[13] = 1;                 // mem_unit (offset 52)
            return mem_->write(a[0], info, 64) ? 0 : -err::kFault;
        }
        default:
            handled = false;
            return 0;
    }
}

int64_t Process::sys_fs(uint32_t nr, const uint32_t a[7], bool& handled) {
    handled = true;
    auto path_arg = [&](uint32_t addr) { return mem_->read_cstr(addr).value_or(std::string()); };
    switch (nr) {
        case sysno::kRead:
            return do_read(static_cast<int>(a[0]), a[1], a[2], true);
        case sysno::kWrite:
            return do_write(static_cast<int>(a[0]), a[1], a[2]);
        case sysno::kReadv:
        case sysno::kWritev: {
            int64_t total = 0;
            for (uint32_t i = 0; i < a[2]; ++i) {
                uint32_t iov[2];
                if (!mem_->read(a[1] + i * 8, iov, 8)) return -err::kFault;
                int64_t r = nr == sysno::kWritev ? do_write(static_cast<int>(a[0]), iov[0], iov[1])
                                                 : do_read(static_cast<int>(a[0]), iov[0], iov[1], total == 0);
                if (r < 0) return total ? total : r;
                total += r;
                if (static_cast<uint32_t>(r) < iov[1]) break;
            }
            return total;
        }
        case sysno::kPread64:
        case sysno::kPwrite64: {
            OpenFile* f = vfs_->get(static_cast<int>(a[0]));
            if (!f || f->kind != FdKind::HostFile) return f ? -err::kSPipe : -err::kBadF;
            long long off = static_cast<long long>(uint64_t(a[4]) | (uint64_t(a[5]) << 32));
            long long saved = file_tell(f->file);
            file_seek(f->file, off, SEEK_SET);
            int64_t r = nr == sysno::kPread64 ? do_read(static_cast<int>(a[0]), a[1], a[2], false)
                                              : do_write(static_cast<int>(a[0]), a[1], a[2]);
            file_seek(f->file, saved, SEEK_SET);
            return r;
        }
        case sysno::kOpen:
            return vfs_->open(guest_path(kAtFdCwd, path_arg(a[0])), static_cast<int>(a[1]));
        case sysno::kOpenat:
            return vfs_->open(guest_path(static_cast<int32_t>(a[0]), path_arg(a[1])), static_cast<int>(a[2]));
        case sysno::kClose:
            return vfs_->close(static_cast<int>(a[0]));
        case sysno::kDup:
            return vfs_->dup(static_cast<int>(a[0]));
        case sysno::kDup2:
        case sysno::kDup3:
            return vfs_->dup_to(static_cast<int>(a[0]), static_cast<int>(a[1]));
        case sysno::kLseek:
        case sysno::kLlseek: {
            OpenFile* f = vfs_->get(static_cast<int>(a[0]));
            if (!f) return -err::kBadF;
            long long off = nr == sysno::kLseek ? static_cast<int32_t>(a[1])
                                                : static_cast<long long>((uint64_t(a[1]) << 32) | a[2]);
            int whence = static_cast<int>(nr == sysno::kLseek ? a[2] : a[4]);
            long long result = 0;
            if (f->kind == FdKind::HostFile) {
                int w = whence == kSeekSet ? SEEK_SET : whence == kSeekCur ? SEEK_CUR : SEEK_END;
                if (file_seek(f->file, off, w) != 0) return -err::kInval;
                result = file_tell(f->file);
            } else if (f->kind == FdKind::Memory || f->kind == FdKind::Directory) {
                long long base = whence == kSeekSet ? 0 : whence == kSeekCur ? static_cast<long long>(f->pos)
                                                                             : static_cast<long long>(f->memory.size());
                result = base + off;
                if (result < 0) return -err::kInval;
                f->pos = static_cast<uint64_t>(result);
                if (f->kind == FdKind::Directory) f->dir_pos = static_cast<size_t>(result);
            } else {
                return -err::kSPipe;
            }
            if (nr == sysno::kLlseek) {
                uint64_t r64 = static_cast<uint64_t>(result);
                return mem_->write(a[3], &r64, 8) ? 0 : -err::kFault;
            }
            return result > 0x7fffffff ? -err::kOverflow : result;
        }
        case sysno::kStat64:
        case sysno::kLstat64: {
            GuestStat st;
            int r = vfs_->stat_path(guest_path(kAtFdCwd, path_arg(a[0])), st);
            return r < 0 ? r : write_stat64(a[1], st);
        }
        case sysno::kFstat64: {
            GuestStat st;
            int r = vfs_->stat_fd(static_cast<int>(a[0]), st);
            return r < 0 ? r : write_stat64(a[1], st);
        }
        case sysno::kFstatat64: {
            GuestStat st;
            std::string p = path_arg(a[1]);
            int r = (p.empty() && (a[3] & kAtEmptyPath))
                        ? vfs_->stat_fd(static_cast<int32_t>(a[0]), st)
                        : vfs_->stat_path(guest_path(static_cast<int32_t>(a[0]), p), st);
            return r < 0 ? r : write_stat64(a[2], st);
        }
        case sysno::kStatx: {
            GuestStat st;
            std::string p = path_arg(a[1]);
            int r = (p.empty() && (a[2] & kAtEmptyPath))
                        ? vfs_->stat_fd(static_cast<int32_t>(a[0]), st)
                        : vfs_->stat_path(guest_path(static_cast<int32_t>(a[0]), p), st);
            return r < 0 ? r : write_statx(a[4], st);
        }
        case sysno::kAccess:
        case sysno::kFaccessat:
        case sysno::kFaccessat2: {
            GuestStat st;
            std::string p = nr == sysno::kAccess ? guest_path(kAtFdCwd, path_arg(a[0]))
                                                 : guest_path(static_cast<int32_t>(a[0]), path_arg(a[1]));
            return vfs_->stat_path(p, st);
        }
        case sysno::kReadlink:
        case sysno::kReadlinkat: {
            bool at = nr == sysno::kReadlinkat;
            std::string p = at ? guest_path(static_cast<int32_t>(a[0]), path_arg(a[1]))
                               : guest_path(kAtFdCwd, path_arg(a[0]));
            uint32_t buf = at ? a[2] : a[1];
            uint32_t size = at ? a[3] : a[2];
            auto target = vfs_->readlink(p);
            if (!target) {
                GuestStat st;
                return vfs_->stat_path(p, st) == 0 ? -err::kInval : -err::kNoEnt;
            }
            uint32_t n = std::min<uint32_t>(size, static_cast<uint32_t>(target->size()));
            return mem_->write(buf, target->data(), n) ? n : -err::kFault;
        }
        case sysno::kGetcwd: {
            if (cwd_.size() + 1 > a[1]) return -err::kRange;
            return mem_->write(a[0], cwd_.c_str(), cwd_.size() + 1) ? static_cast<int64_t>(cwd_.size() + 1)
                                                                   : -err::kFault;
        }
        case sysno::kChdir: {
            std::string p = guest_path(kAtFdCwd, path_arg(a[0]));
            GuestStat st;
            int r = vfs_->stat_path(p, st);
            if (r < 0) return r;
            if ((st.mode & 0170000) != 0040000) return -err::kNotDir;
            cwd_ = p;
            return 0;
        }
        case sysno::kGetdents64: {
            OpenFile* f = vfs_->get(static_cast<int>(a[0]));
            if (!f) return -err::kBadF;
            if (f->kind != FdKind::Directory) return -err::kNotDir;
            std::vector<uint8_t> out;
            while (f->dir_pos < f->dir_entries.size()) {
                const std::string& name = f->dir_entries[f->dir_pos];
                uint16_t reclen = static_cast<uint16_t>((19 + name.size() + 1 + 7) & ~size_t(7));
                if (out.size() + reclen > a[2]) break;
                size_t base = out.size();
                out.resize(base + reclen, 0);
                uint64_t ino = f->dir_pos + 1, off = f->dir_pos + 1;
                std::memcpy(&out[base], &ino, 8);
                std::memcpy(&out[base + 8], &off, 8);
                std::memcpy(&out[base + 16], &reclen, 2);
                out[base + 18] = f->dir_pos < f->dir_types.size() ? f->dir_types[f->dir_pos] : 0;
                std::memcpy(&out[base + 19], name.c_str(), name.size() + 1);
                ++f->dir_pos;
            }
            if (out.empty() && f->dir_pos < f->dir_entries.size()) return -err::kInval;
            return mem_->write(a[1], out.data(), out.size()) ? static_cast<int64_t>(out.size()) : -err::kFault;
        }
        case sysno::kIoctl: {
            OpenFile* f = vfs_->get(static_cast<int>(a[0]));
            if (!f) return -err::kBadF;
            if (a[1] == kRndGetEntCnt && f->kind == FdKind::Random) {
                return mem_->write_u32(a[2], 256) ? 0 : -err::kFault;
            }
            if (a[1] == kFionbio) return 0;
            (void)kTcgets;
            return -err::kNoTty;
        }
        case sysno::kFcntl64: {
            if (!vfs_->get(static_cast<int>(a[0]))) return -err::kBadF;
            switch (a[1]) {
                case kFDupFd:
                case kFDupFdCloexec:
                    return vfs_->dup(static_cast<int>(a[0]), static_cast<int>(a[2]));
                case kFGetFd:
                case kFSetFd:
                case kFSetFl:
                    return 0;
                case kFGetFl:
                    return 2;  // O_RDWR
                default:
                    return -err::kInval;
            }
        }
        case sysno::kStatfs64:
        case sysno::kFstatfs64:
        case sysno::kMkdirat:
        case sysno::kUnlinkat:
            return -err::kPerm;
        default:
            handled = false;
            return 0;
    }
}

}  // namespace pemu
