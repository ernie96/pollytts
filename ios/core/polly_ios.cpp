// C interface for the iOS speech extension; see polly_ios.h. The engine handling itself is the
// Android build's (android_engines.cpp), which has no Android dependency except logging.
#include "polly_ios.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <memory>
#include <string>

#include "android_engines.h"
#include "tflite_bridge/bridge.h"

struct PollyEngines {
    std::unique_ptr<pollyandroid::AndroidEngines> impl;
};

namespace {

void copy_error(const std::string& msg, char* error, size_t error_size) {
    if (!error || error_size == 0) return;
    const size_t n = msg.size() < error_size - 1 ? msg.size() : error_size - 1;
    std::memcpy(error, msg.data(), n);
    error[n] = '\0';
}

class CallbackSink : public pollyandroid::AudioSink {
public:
    CallbackSink(polly_start_fn on_start, polly_audio_fn on_audio, void* context)
        : on_start_(on_start), on_audio_(on_audio), context_(context) {}

    bool start(int sample_rate) override { return !on_start_ || on_start_(context_, sample_rate) != 0; }

    bool frame(const uint8_t* pcm, size_t bytes) override {
        if (!on_audio_) return true;
        return on_audio_(context_, reinterpret_cast<const int16_t*>(pcm), bytes / sizeof(int16_t)) != 0;
    }

private:
    polly_start_fn on_start_;
    polly_audio_fn on_audio_;
    void* context_;
};

}  // namespace

extern "C" PollyEngines* polly_create(const char* bundle_dir, const char* state_dir, char* error,
                                      size_t error_size) {
    if (!bundle_dir || !state_dir) {
        copy_error("no bundle or state folder given", error, error_size);
        return nullptr;
    }
    // Only the ahead-of-time backend exists in this build (no JIT on iOS).
    setenv("PEMU_CPU", "aot", 1);
    try {
#ifdef POLLYTTS_TFLITE_STATIC
        const std::string tflite = tflb::kLinkedLibrary;
#else
        const std::string tflite;  // TensorFlow Lite runs emulated
#endif
        auto engines = std::make_unique<PollyEngines>();
        engines->impl = std::make_unique<pollyandroid::AndroidEngines>(bundle_dir, state_dir, tflite);
        std::string warnings;
        if (!engines->impl->init(warnings)) {
            copy_error(warnings.empty() ? "no voices found in " + std::string(bundle_dir) : warnings, error,
                       error_size);
            return nullptr;
        }
        return engines.release();
    } catch (const std::exception& e) {
        copy_error(e.what(), error, error_size);
        return nullptr;
    }
}

extern "C" void polly_destroy(PollyEngines* engines) { delete engines; }

extern "C" int polly_load(PollyEngines* engines, const char* voice_id, char* error, size_t error_size) {
    if (!engines || !voice_id) {
        copy_error("no engine or voice", error, error_size);
        return 0;
    }
    try {
        const std::string reply = engines->impl->load(voice_id);
        if (reply.rfind("LOADED ", 0) == 0) return 1;
        copy_error(reply.rfind("ERR ", 0) == 0 ? reply.substr(4) : reply, error, error_size);
        return 0;
    } catch (const std::exception& e) {
        copy_error(e.what(), error, error_size);
        return 0;
    }
}

extern "C" int polly_speak(PollyEngines* engines, const char* voice_id, double rate, double pitch, const char* text,
                           polly_start_fn on_start, polly_audio_fn on_audio, void* context, char* error,
                           size_t error_size) {
    if (!engines || !voice_id || !text) {
        copy_error("no engine, voice or text", error, error_size);
        return POLLY_SPEAK_FAILED;
    }
    try {
        CallbackSink sink(on_start, on_audio, context);
        std::string err;
        const int status = engines->impl->speak(voice_id, rate, pitch, text, sink, err);
        if (!err.empty()) copy_error(err, error, error_size);
        return status;
    } catch (const std::exception& e) {
        copy_error(e.what(), error, error_size);
        return POLLY_SPEAK_FAILED;
    }
}

extern "C" void polly_stop(PollyEngines* engines) {
    if (engines) engines->impl->stop();
}
