// Links the iOS core into a program to show that every symbol resolves (used with the Android NDK
// on Windows as a portability check; it is not part of the app). With arguments it also tries to
// speak: link_check BUNDLE STATE VOICE TEXT.
#include <cstdio>

#include "polly_ios.h"

namespace {
int on_start(void*, int rate) {
    std::printf("audio at %d Hz\n", rate);
    return 1;
}
int on_audio(void* ctx, const int16_t*, size_t count) {
    *static_cast<size_t*>(ctx) += count;
    return 1;
}
}  // namespace

int main(int argc, char** argv) {
    if (argc != 5) {
        std::printf("usage: polly_ios_link_check BUNDLE STATE VOICE TEXT\n");
        return 2;
    }
    char err[512] = {};
    PollyEngines* e = polly_create(argv[1], argv[2], err, sizeof(err));
    if (!e) {
        std::printf("create failed: %s\n", err);
        return 1;
    }
    if (!polly_load(e, argv[3], err, sizeof(err))) {
        std::printf("load failed: %s\n", err);
        polly_destroy(e);
        return 1;
    }
    size_t samples = 0;
    const int status = polly_speak(e, argv[3], 1.0, 1.0, argv[4], on_start, on_audio, &samples, err, sizeof(err));
    std::printf("status %d, %zu samples %s\n", status, samples, err);
    polly_destroy(e);
    return status == POLLY_SPEAK_DONE ? 0 : 1;
}
