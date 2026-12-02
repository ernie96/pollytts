// Guest file system: guest paths are mapped onto host folders by longest-prefix mounts, plus a
// few synthetic files (/dev/null, /dev/urandom, /proc/self/...). Holds the guest fd table.
#pragma once

#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace pemu {

// UTF-8 std::string <-> filesystem path (C++20 made u8path/u8string use char8_t).
inline std::filesystem::path utf8_path(const std::string& s) {
    return std::filesystem::path(std::u8string(s.begin(), s.end()));
}
inline std::string path_utf8(const std::filesystem::path& p) {
    std::u8string u = p.u8string();
    return std::string(u.begin(), u.end());
}

struct Mount {
    std::string guest;            // absolute, no trailing slash ("/" allowed)
    std::filesystem::path host;   // folder or file on the host
};

struct GuestStat {
    uint64_t size = 0;
    uint32_t mode = 0;  // S_IF* | permission bits
    uint64_t ino = 0;
    int64_t mtime = 0;
};

enum class FdKind { Stdin, Stdout, Stderr, HostFile, Directory, Memory, Null, Random, Socket };

struct OpenFile {
    FdKind kind = FdKind::Null;
    std::string guest_path;
    std::FILE* file = nullptr;               // HostFile
    std::vector<std::string> dir_entries;    // Directory (names)
    std::vector<uint8_t> dir_types;          // Directory: DT_DIR (4) or DT_REG (8), same order
    size_t dir_pos = 0;
    std::string memory;                      // Memory (synthetic file contents)
    uint64_t pos = 0;                        // Memory/Directory position
    bool append = false;
    ~OpenFile();
};

// Linux errno values used by the syscall layer.
namespace err {
constexpr int kPerm = 1, kNoEnt = 2, kIo = 5, kBadF = 9, kAgain = 11, kNoMem = 12, kAcces = 13,
              kFault = 14, kExist = 17, kNotDir = 20, kIsDir = 21, kInval = 22, kMFile = 24,
              kNoTty = 25, kSPipe = 29, kRange = 34, kNoSys = 38, kNotEmpty = 39, kNoTSock = 88,
              kAfNoSupport = 97, kTimedOut = 110, kOverflow = 75;
}

class Vfs {
public:
    Vfs(std::vector<Mount> mounts, std::string exe_guest_path);

    // Joins cwd and path, removes "." and ".." components.
    static std::string normalize(const std::string& cwd, const std::string& path);
    std::optional<std::filesystem::path> to_host(const std::string& guest_abs) const;

    // Returns fd >= 0 or -errno.
    int open(const std::string& guest_abs, int flags);
    int close(int fd);
    OpenFile* get(int fd);
    int dup(int fd, int min_fd = 0);
    int dup_to(int fd, int target);

    // -errno on failure.
    int stat_path(const std::string& guest_abs, GuestStat& st) const;
    int stat_fd(int fd, GuestStat& st);
    std::optional<std::string> readlink(const std::string& guest_abs) const;

    const std::string& exe_path() const { return exe_; }

private:
    int install(std::shared_ptr<OpenFile> f, int min_fd = 0);

    std::vector<Mount> mounts_;
    std::string exe_;
    std::map<int, std::shared_ptr<OpenFile>> fds_;
};

}  // namespace pemu
