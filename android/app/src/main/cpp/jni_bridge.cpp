// JNI functions behind io.github.ernie96.pollytts.NativeEngine.
#include <android/log.h>
#include <jni.h>
#include <unistd.h>

#include <memory>
#include <mutex>
#include <string>
#include <thread>

#include "android_engines.h"

namespace {

constexpr char kTag[] = "pollytts";
constexpr char kStderrTag[] = "pollytts.stderr";  // also carries other libraries' stderr
constexpr jsize kJavaBufferBytes = 64 * 1024;

std::mutex g_mu;
std::shared_ptr<pollyandroid::AndroidEngines> g_engines;

std::shared_ptr<pollyandroid::AndroidEngines> engines() {
    std::lock_guard lock(g_mu);
    return g_engines;
}

std::string to_utf8(JNIEnv* env, jstring s) {
    if (!s) return {};
    // GetStringUTFChars gives modified UTF-8; convert from UTF-16 so characters outside the BMP
    // reach the engine as standard UTF-8.
    const jsize len = env->GetStringLength(s);
    const jchar* chars = env->GetStringChars(s, nullptr);
    std::string out;
    out.reserve(static_cast<size_t>(len));
    for (jsize i = 0; i < len; ++i) {
        uint32_t c = chars[i];
        if (c >= 0xd800 && c <= 0xdbff && i + 1 < len && chars[i + 1] >= 0xdc00 && chars[i + 1] <= 0xdfff) {
            c = 0x10000 + ((c - 0xd800) << 10) + (chars[i + 1] - 0xdc00);
            ++i;
        } else if (c >= 0xd800 && c <= 0xdfff) {
            c = 0xfffd;  // unpaired surrogate
        }
        if (c < 0x80) {
            out.push_back(static_cast<char>(c));
        } else if (c < 0x800) {
            out.push_back(static_cast<char>(0xc0 | (c >> 6)));
            out.push_back(static_cast<char>(0x80 | (c & 0x3f)));
        } else if (c < 0x10000) {
            out.push_back(static_cast<char>(0xe0 | (c >> 12)));
            out.push_back(static_cast<char>(0x80 | ((c >> 6) & 0x3f)));
            out.push_back(static_cast<char>(0x80 | (c & 0x3f)));
        } else {
            out.push_back(static_cast<char>(0xf0 | (c >> 18)));
            out.push_back(static_cast<char>(0x80 | ((c >> 12) & 0x3f)));
            out.push_back(static_cast<char>(0x80 | ((c >> 6) & 0x3f)));
            out.push_back(static_cast<char>(0x80 | (c & 0x3f)));
        }
    }
    env->ReleaseStringChars(s, chars);
    return out;
}

// The emulator and the engines write diagnostics to stderr, which Android discards; send it to logcat.
void forward_stderr_to_logcat() {
    int fds[2];
    if (pipe(fds) != 0) return;
    if (dup2(fds[1], STDERR_FILENO) < 0) {
        close(fds[0]);
        close(fds[1]);
        return;
    }
    close(fds[1]);
    std::thread([fd = fds[0]] {
        std::string line;
        char buf[1024];
        for (;;) {
            ssize_t n = read(fd, buf, sizeof(buf));
            if (n <= 0) break;
            for (ssize_t i = 0; i < n; ++i) {
                if (buf[i] == '\n' || line.size() >= 900) {
                    __android_log_write(ANDROID_LOG_DEBUG, kStderrTag, line.c_str());
                    line.clear();
                    if (buf[i] == '\n') continue;
                }
                line.push_back(buf[i]);
            }
        }
    }).detach();
}

// Calls the Kotlin NativeEngine.AudioSink for one utterance.
class JavaSink final : public pollyandroid::AudioSink {
public:
    JavaSink(JNIEnv* env, jobject sink) : env_(env), sink_(sink) {
        jclass cls = env->GetObjectClass(sink);
        on_start_ = env->GetMethodID(cls, "onStart", "(I)Z");
        on_audio_ = env->GetMethodID(cls, "onAudio", "([BI)Z");
        env->DeleteLocalRef(cls);
        buffer_ = static_cast<jbyteArray>(env->NewGlobalRef(env->NewByteArray(kJavaBufferBytes)));
    }
    ~JavaSink() override {
        if (buffer_) env_->DeleteGlobalRef(buffer_);
    }
    JavaSink(const JavaSink&) = delete;
    JavaSink& operator=(const JavaSink&) = delete;

    bool ok() const { return on_start_ && on_audio_ && buffer_; }

    bool start(int sample_rate) override {
        jboolean r = env_->CallBooleanMethod(sink_, on_start_, static_cast<jint>(sample_rate));
        return !clear_exception() && r;
    }

    bool frame(const uint8_t* pcm, size_t bytes) override {
        while (bytes > 0) {
            jsize n = bytes < static_cast<size_t>(kJavaBufferBytes) ? static_cast<jsize>(bytes) : kJavaBufferBytes;
            env_->SetByteArrayRegion(buffer_, 0, n, reinterpret_cast<const jbyte*>(pcm));
            jboolean r = env_->CallBooleanMethod(sink_, on_audio_, buffer_, static_cast<jint>(n));
            if (clear_exception() || !r) return false;
            pcm += n;
            bytes -= static_cast<size_t>(n);
        }
        return true;
    }

private:
    bool clear_exception() {
        if (!env_->ExceptionCheck()) return false;
        env_->ExceptionDescribe();
        env_->ExceptionClear();
        return true;
    }

    JNIEnv* env_;
    jobject sink_;
    jmethodID on_start_ = nullptr;
    jmethodID on_audio_ = nullptr;
    jbyteArray buffer_ = nullptr;
};

void throw_state(JNIEnv* env, const char* msg) {
    jclass cls = env->FindClass("java/lang/IllegalStateException");
    if (cls) env->ThrowNew(cls, msg);
}

}  // namespace

extern "C" {

JNIEXPORT jint JNI_OnLoad(JavaVM*, void*) {
    forward_stderr_to_logcat();
    return JNI_VERSION_1_6;
}

// Reads the catalog in bundleDir. Returns one line per voice: id, engine, language, gender, rate, name
// separated by tabs. The array is empty when no voices were found.
JNIEXPORT jobjectArray JNICALL Java_io_github_ernie96_pollytts_NativeEngine_nativeInit(JNIEnv* env, jclass,
                                                                                     jstring bundle_dir,
                                                                                     jstring state_dir,
                                                                                     jstring tflite_library) {
    auto e = std::make_shared<pollyandroid::AndroidEngines>(to_utf8(env, bundle_dir), to_utf8(env, state_dir),
                                                             to_utf8(env, tflite_library));
    std::string warnings;
    e->init(warnings);
    if (!warnings.empty()) __android_log_write(ANDROID_LOG_INFO, kTag, warnings.c_str());
    std::shared_ptr<pollyandroid::AndroidEngines> old;
    {
        std::lock_guard lock(g_mu);
        old = std::move(g_engines);
        g_engines = e;
    }
    if (old) old->stop();
    old.reset();  // engines shut down once no call is using them any more

    const auto& voices = e->voices();
    jclass string_cls = env->FindClass("java/lang/String");
    jobjectArray out = env->NewObjectArray(static_cast<jsize>(voices.size()), string_cls, nullptr);
    for (size_t i = 0; i < voices.size(); ++i) {
        const auto& v = voices[i];
        std::string line = v.id + "\t" + (v.engine == pollyhost::Engine::Neural ? "neural" : "ivona") + "\t" +
                           v.language + "\t" + v.gender + "\t" + std::to_string(v.sample_rate) + "\t" + v.name;
        jstring js = env->NewStringUTF(line.c_str());
        env->SetObjectArrayElement(out, static_cast<jsize>(i), js);
        env->DeleteLocalRef(js);
    }
    return out;
}

JNIEXPORT jstring JNICALL Java_io_github_ernie96_pollytts_NativeEngine_nativeLoad(JNIEnv* env, jclass,
                                                                                jstring voice_id) {
    auto e = engines();
    std::string reply = e ? e->load(to_utf8(env, voice_id)) : "ERR not initialised";
    return env->NewStringUTF(reply.c_str());
}

// Returns 0 finished, 1 stopped, 2 engine error part way, -1 failed before any audio
// (the message is passed to sink.onError).
JNIEXPORT jint JNICALL Java_io_github_ernie96_pollytts_NativeEngine_nativeSpeak(JNIEnv* env, jclass,
                                                                              jstring voice_id, jfloat rate,
                                                                              jfloat pitch, jstring text,
                                                                              jobject sink) {
    auto e = engines();
    if (!e) {
        throw_state(env, "NativeEngine.init was not called");
        return pollyandroid::kSpeakFailed;
    }
    JavaSink js(env, sink);
    if (!js.ok()) {
        throw_state(env, "audio sink is missing onStart or onAudio");
        return pollyandroid::kSpeakFailed;
    }
    std::string error;
    int r = e->speak(to_utf8(env, voice_id), rate, pitch, to_utf8(env, text), js, error);
    if (r == pollyandroid::kSpeakFailed || r == pollyandroid::kSpeakEngineError) {
        __android_log_print(ANDROID_LOG_WARN, kTag, "speak failed: %s", error.c_str());
        jclass cls = env->GetObjectClass(sink);
        jmethodID on_error = env->GetMethodID(cls, "onError", "(Ljava/lang/String;)V");
        env->DeleteLocalRef(cls);
        if (on_error) {
            jstring msg = env->NewStringUTF(error.c_str());
            env->CallVoidMethod(sink, on_error, msg);
            env->DeleteLocalRef(msg);
            if (env->ExceptionCheck()) env->ExceptionClear();
        } else if (env->ExceptionCheck()) {
            env->ExceptionClear();
        }
    }
    return r;
}

JNIEXPORT void JNICALL Java_io_github_ernie96_pollytts_NativeEngine_nativeStop(JNIEnv*, jclass) {
    if (auto e = engines()) e->stop();
}

JNIEXPORT jboolean JNICALL Java_io_github_ernie96_pollytts_NativeEngine_nativeUsesNativeTflite(JNIEnv*, jclass) {
    auto e = engines();
    return e && e->native_tflite();
}

}  // extern "C"
