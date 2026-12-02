// ARM EABI Linux system call numbers used by the emulator (arch/arm/tools/syscall.tbl).
#pragma once

#include <cstdint>

namespace pemu::sysno {

constexpr uint32_t kExit = 1, kFork = 2, kRead = 3, kWrite = 4, kOpen = 5, kClose = 6,
                   kExecve = 11, kChdir = 12, kLseek = 19, kGetpid = 20, kAccess = 33, kKill = 37, kSigaction = 67,
                   kDup = 41, kBrk = 45, kIoctl = 54, kUmask = 60, kDup2 = 63, kGetppid = 64,
                   kGettimeofday = 78, kReadlink = 85, kMunmap = 91, kSetpriority = 97,
                   kSysinfo = 116, kClone = 120, kUname = 122, kMprotect = 125, kPersonality = 136,
                   kLlseek = 140, kReadv = 145, kWritev = 146, kSchedSetscheduler = 156,
                   kSchedYield = 158, kNanosleep = 162, kMremap = 163, kPoll = 168, kPrctl = 172,
                   kRtSigaction = 174, kRtSigprocmask = 175, kPread64 = 180, kPwrite64 = 181,
                   kGetcwd = 183, kSigaltstack = 186, kVfork = 190, kUgetrlimit = 191, kMmap2 = 192,
                   kStat64 = 195, kLstat64 = 196, kFstat64 = 197, kGetuid32 = 199, kGetgid32 = 200,
                   kGeteuid32 = 201, kGetegid32 = 202, kGetdents64 = 217, kMadvise = 220,
                   kFcntl64 = 221, kGettid = 224, kTkill = 238, kFutex = 240,
                   kSchedSetaffinity = 241, kSchedGetaffinity = 242, kExitGroup = 248,
                   kSetTidAddress = 256, kClockGettime = 263, kClockGetres = 264,
                   kClockNanosleep = 265, kStatfs64 = 266, kFstatfs64 = 267, kTgkill = 268,
                   kSocket = 281, kConnect = 283, kOpenat = 322, kMkdirat = 323, kFstatat64 = 327,
                   kUnlinkat = 328, kReadlinkat = 332, kFaccessat = 334, kPselect6 = 335,
                   kPpoll = 336, kSetRobustList = 338, kDup3 = 358, kPrlimit64 = 369,
                   kGetrandom = 384, kMembarrier = 389, kStatx = 397, kRseq = 398,
                   kClockGettime64 = 403, kClockGetresTime64 = 406, kClockNanosleepTime64 = 407,
                   kPselect6Time64 = 413, kPpollTime64 = 414, kFutexTime64 = 422,
                   kFaccessat2 = 439;

// ARM private calls.
constexpr uint32_t kArmCacheflush = 0xf0002, kArmSetTls = 0xf0005;

}  // namespace pemu::sysno
