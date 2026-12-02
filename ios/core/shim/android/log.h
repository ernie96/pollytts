// Stand-in for the NDK's <android/log.h> so the iOS build can reuse
// android/app/src/main/cpp/android_engines.cpp unchanged. Messages go to the unified log
// (Console.app, or `log stream` on a Mac) on Apple platforms and to stderr elsewhere.
#pragma once

#include <cstdarg>
#include <cstdio>

#ifdef __APPLE__
#include <os/log.h>
#endif

enum {
    ANDROID_LOG_DEBUG = 3,
    ANDROID_LOG_INFO = 4,
    ANDROID_LOG_WARN = 5,
    ANDROID_LOG_ERROR = 6,
};

inline int __android_log_print(int prio, const char* tag, const char* fmt, ...) {
    char msg[1024];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
#ifdef __APPLE__
    const os_log_type_t type = prio >= ANDROID_LOG_ERROR ? OS_LOG_TYPE_ERROR
                               : prio >= ANDROID_LOG_INFO ? OS_LOG_TYPE_DEFAULT
                                                         : OS_LOG_TYPE_DEBUG;
    os_log_with_type(OS_LOG_DEFAULT, type, "%{public}s: %{public}s", tag, msg);
#else
    (void)prio;
    std::fprintf(stderr, "%s: %s\n", tag, msg);
#endif
    return 0;
}
