#include "vfs.h"

#include <algorithm>
#include <chrono>
#include <system_error>

namespace pemu {

namespace fs = std::filesystem;

namespace {

// ARM Linux open(2) flags.
constexpr int kAccMode = 3;
constexpr int kORdOnly = 0;
constexpr int kOCreat = 0100;
constexpr int kOExcl = 0200;
constexpr int kOTrunc = 01000;
constexpr int kOAppend = 02000;
constexpr int kODirectory = 040000;

constexpr uint32_t kSIfReg = 0100000;
constexpr uint32_t kSIfDir = 0040000;
constexpr uint32_t kSIfChr = 0020000;
constexpr uint32_t kSIfLnk = 0120000;

constexpr char kCpuInfo[] =
    "processor\t: 0\n"
    "model name\t: ARMv7 Processor rev 3 (v7l)\n"
    "BogoMIPS\t: 48.00\n"
    "Features\t: half thumb fastmult vfp edsp neon vfpv3 tls vfpv4 idiva idivt vfpd32 lpae\n"
    "CPU implementer\t: 0x41\nCPU architecture: 7\nCPU variant\t: 0x0\nCPU part\t: 0xc0f\n"
    "CPU revision\t: 3\n\nHardware\t: pollytts\n";

const char* synthetic_memory_file(const std::string& p) {
    if (p == "/sys/devices/system/cpu/online" || p == "/sys/devices/system/cpu/possible" ||
        p == "/sys/devices/system/cpu/present") {
        return "0\n";
    }
    if (p == "/proc/cpuinfo") return kCpuInfo;
    return nullptr;
}

uint64_t path_inode(const std::string& p) {
    return (std::hash<std::string>{}(p) & 0x7fffffffULL) | 1;  // fits a 32-bit st_ino
}

std::FILE* host_fopen(const fs::path& p, const char* mode) {
#ifdef _WIN32
    std::wstring wmode(mode, mode + std::char_traits<char>::length(mode));
    return _wfsopen(p.c_str(), wmode.c_str(), 0x40 /* _SH_DENYNO */);
#else
    return std::fopen(p.c_str(), mode);
#endif
}

}  // namespace

OpenFile::~OpenFile() {
    if (file) std::fclose(file);
}

Vfs::Vfs(std::vector<Mount> mounts, std::string exe_guest_path)
    : mounts_(std::move(mounts)), exe_(std::move(exe_guest_path)) {
    std::sort(mounts_.begin(), mounts_.end(),
              [](const Mount& a, const Mount& b) { return a.guest.size() > b.guest.size(); });
    auto make = [](FdKind k, const char* name) {
        auto f = std::make_shared<OpenFile>();
        f->kind = k;
        f->guest_path = name;
        return f;
    };
    fds_[0] = make(FdKind::Stdin, "/dev/stdin");
    fds_[1] = make(FdKind::Stdout, "/dev/stdout");
    fds_[2] = make(FdKind::Stderr, "/dev/stderr");
}

std::string Vfs::normalize(const std::string& cwd, const std::string& path) {
    std::string full = (!path.empty() && path[0] == '/') ? path : cwd + "/" + path;
    std::vector<std::string> parts;
    size_t i = 0;
    while (i <= full.size()) {
        size_t j = full.find('/', i);
        if (j == std::string::npos) j = full.size();
        std::string part = full.substr(i, j - i);
        if (part == "..") {
            if (!parts.empty()) parts.pop_back();
        } else if (!part.empty() && part != ".") {
            parts.push_back(part);
        }
        i = j + 1;
    }
    std::string out;
    for (const auto& p : parts) out += "/" + p;
    return out.empty() ? "/" : out;
}

std::optional<fs::path> Vfs::to_host(const std::string& guest_abs) const {
    for (const auto& m : mounts_) {
        if (m.guest == "/") return m.host / utf8_path(guest_abs.substr(1));
        if (guest_abs == m.guest) return m.host;
        if (guest_abs.size() > m.guest.size() && guest_abs.compare(0, m.guest.size(), m.guest) == 0 &&
            guest_abs[m.guest.size()] == '/') {
            return m.host / utf8_path(guest_abs.substr(m.guest.size() + 1));
        }
    }
    return std::nullopt;
}

int Vfs::install(std::shared_ptr<OpenFile> f, int min_fd) {
    for (int fd = min_fd; fd < 1024; ++fd) {
        if (!fds_.count(fd)) {
            fds_[fd] = std::move(f);
            return fd;
        }
    }
    return -err::kMFile;
}

OpenFile* Vfs::get(int fd) {
    auto it = fds_.find(fd);
    return it == fds_.end() ? nullptr : it->second.get();
}

int Vfs::close(int fd) { return fds_.erase(fd) ? 0 : -err::kBadF; }

int Vfs::dup(int fd, int min_fd) {
    auto it = fds_.find(fd);
    if (it == fds_.end()) return -err::kBadF;
    return install(it->second, min_fd);
}

int Vfs::dup_to(int fd, int target) {
    auto it = fds_.find(fd);
    if (it == fds_.end() || target < 0 || target >= 1024) return -err::kBadF;
    if (fd == target) return target;
    fds_[target] = it->second;
    return target;
}

int Vfs::open(const std::string& path_in, int flags) {
    const std::string p = path_in == "/proc/self/exe" ? exe_ : path_in;
    auto f = std::make_shared<OpenFile>();
    f->guest_path = p;
    if (p == "/dev/null" || p == "/dev/zero") {
        f->kind = FdKind::Null;
        return install(f);
    }
    if (p == "/dev/urandom" || p == "/dev/random") {
        f->kind = FdKind::Random;
        return install(f);
    }
    if (p == "/dev/stderr") return dup(2);
    if (p == "/dev/stdout") return dup(1);
    if (const char* mem = synthetic_memory_file(p)) {
        f->kind = FdKind::Memory;
        f->memory = mem;
        return install(f);
    }

    auto host = to_host(p);
    if (!host) return -err::kNoEnt;
    std::error_code ec;
    bool exists = fs::exists(*host, ec);
    bool is_dir = exists && fs::is_directory(*host, ec);

    if ((flags & kODirectory) && !is_dir) return exists ? -err::kNotDir : -err::kNoEnt;
    if (is_dir) {
        if ((flags & kAccMode) != kORdOnly) return -err::kIsDir;
        f->kind = FdKind::Directory;
        constexpr uint8_t kDtDir = 4, kDtReg = 8;
        f->dir_entries = {".", ".."};
        f->dir_types = {kDtDir, kDtDir};
        for (const auto& e : fs::directory_iterator(*host, ec)) {
            f->dir_entries.push_back(path_utf8(e.path().filename()));
            std::error_code type_ec;
            f->dir_types.push_back(e.is_directory(type_ec) ? kDtDir : kDtReg);
        }
        return install(f);
    }
    if (exists && (flags & kOCreat) && (flags & kOExcl)) return -err::kExist;
    if (!exists && !(flags & kOCreat)) return -err::kNoEnt;

    const char* mode = "rb";
    int acc = flags & kAccMode;
    if (acc != kORdOnly) {
        if (!exists || (flags & kOTrunc)) mode = "w+b";
        else mode = "r+b";
    }
    f->file = host_fopen(*host, mode);
    if (!f->file) return exists ? -err::kAcces : -err::kNoEnt;
    f->kind = FdKind::HostFile;
    f->append = (flags & kOAppend) != 0;
    return install(f);
}

int Vfs::stat_path(const std::string& path_in, GuestStat& st) const {
    const std::string p = path_in == "/proc/self/exe" ? exe_ : path_in;
    st = GuestStat{};
    st.ino = path_inode(p);
    if (p == "/dev/null" || p == "/dev/zero" || p == "/dev/urandom" || p == "/dev/random") {
        st.mode = kSIfChr | 0666;
        return 0;
    }
    if (const char* mem = synthetic_memory_file(p)) {
        st.mode = kSIfReg | 0444;
        st.size = std::char_traits<char>::length(mem);
        return 0;
    }
    auto host = to_host(p);
    if (!host) return -err::kNoEnt;
    std::error_code ec;
    auto status = fs::status(*host, ec);
    if (ec || !fs::exists(status)) return -err::kNoEnt;
    if (fs::is_directory(status)) {
        st.mode = kSIfDir | 0755;
        st.size = 4096;
    } else {
        st.mode = kSIfReg | 0755;
        st.size = fs::file_size(*host, ec);
    }
    auto t = fs::last_write_time(*host, ec);
    if (!ec) {
#ifdef _WIN32
        auto sys = std::chrono::clock_cast<std::chrono::system_clock>(t);
#else
        auto sys = fs::file_time_type::clock::to_sys(t);  // libc++ has no clock_cast yet
#endif
        st.mtime = std::chrono::duration_cast<std::chrono::seconds>(sys.time_since_epoch()).count();
    }
    return 0;
}

int Vfs::stat_fd(int fd, GuestStat& st) {
    OpenFile* f = get(fd);
    if (!f) return -err::kBadF;
    switch (f->kind) {
        case FdKind::Stdin:
        case FdKind::Stdout:
        case FdKind::Stderr:
            st = GuestStat{};
            st.mode = 0010000 | 0600;  // FIFO
            st.ino = 100 + static_cast<uint64_t>(fd);
            return 0;
        case FdKind::Memory:
            st = GuestStat{};
            st.mode = kSIfReg | 0444;
            st.size = f->memory.size();
            st.ino = path_inode(f->guest_path);
            return 0;
        default:
            return stat_path(f->guest_path, st);
    }
}

std::optional<std::string> Vfs::readlink(const std::string& p) const {
    if (p == "/proc/self/exe") return exe_;
    const std::string fd_prefix = "/proc/self/fd/";
    if (p.compare(0, fd_prefix.size(), fd_prefix) == 0) {
        int fd = std::atoi(p.c_str() + fd_prefix.size());
        auto it = fds_.find(fd);
        if (it != fds_.end()) return it->second->guest_path;
    }
    (void)kSIfLnk;
    return std::nullopt;
}

}  // namespace pemu
