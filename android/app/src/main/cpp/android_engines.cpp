#include "android_engines.h"

#include <android/log.h>

#include <cstdio>
#include <cstdlib>
#include <fstream>

#include "server/silence_trim.h"
#include "tflite_bridge/bridge.h"

namespace pollyandroid {

namespace fs = std::filesystem;
using pollyhost::Engine;
using pollyhost::EngineWorker;
using pollyhost::Voice;

namespace {

constexpr char kTag[] = "pollytts";
constexpr int kLoadTimeoutMs = 60000;
constexpr int kAudioTimeoutMs = 60000;
constexpr int kStopPollMs = 5;  // how often a waiting speak() checks for stop()
constexpr char kIvonaVoiceDir[] = "/data/securedStorageLocation/com.amazon.providers.contentsupport/tts/ivona";
constexpr char kWarmUpText[] = "Warming up: File menu, 3 items. Is it 10:45? Yes! Read 1,250 words, e.g. 42%.";

uint32_t le32(const uint8_t b[4]) {
    return uint32_t(b[0]) | (uint32_t(b[1]) << 8) | (uint32_t(b[2]) << 16) | (uint32_t(b[3]) << 24);
}

std::string speak_header(const std::string& voice_id, double rate, double pitch, size_t text_bytes) {
    char nums[96];
    std::snprintf(nums, sizeof(nums), "\t%.3f\t%.3f\t1\t0\t-\t%zu\n", rate, pitch, text_bytes);
    return voice_id + nums;
}

// Reads one streamed reply after "AUDIO <rate>" until END, handing frames to on_frame.
// Returns false if the engine stopped answering. status gets the END status.
template <typename OnFrame>
bool read_frames(EngineWorker& eng, OnFrame on_frame, int& status) {
    std::vector<uint8_t> buf;
    for (;;) {
        uint8_t hdr[4];
        if (!eng.read_exact(hdr, 4, kAudioTimeoutMs)) return false;
        uint32_t n = le32(hdr);
        if (n == 0) break;
        buf.resize(n);
        if (!eng.read_exact(buf.data(), n, kAudioTimeoutMs)) return false;
        on_frame(buf.data(), static_cast<size_t>(n));
    }
    std::string end;
    if (!eng.read_line(end, kAudioTimeoutMs) || end.rfind("END ", 0) != 0) return false;
    long samples = 0;
    status = kSpeakEngineError;
    std::sscanf(end.c_str() + 4, "%ld %d", &samples, &status);
    return true;
}

}  // namespace

AndroidEngines::AndroidEngines(fs::path bundle, fs::path state_dir, std::string tflite_library)
    : bundle_(std::move(bundle)), state_dir_(std::move(state_dir)), tflite_library_(std::move(tflite_library)) {}

AndroidEngines::~AndroidEngines() {
    stop();
    std::lock_guard lock(engines_mu_);
    neural_.reset();
    ivona_.reset();
}

bool AndroidEngines::init(std::string& warnings) {
    voices_ = pollyhost::load_catalog(bundle_, warnings);
    return !voices_.empty();
}

const Voice* AndroidEngines::find(const std::string& id) const {
    for (const auto& v : voices_) {
        if (v.id == id) return &v;
    }
    return nullptr;
}

std::shared_ptr<EngineWorker> AndroidEngines::make_neural(std::string& error) {
    const fs::path m = bundle_ / "madeleine_ntts";
    pemu::ProcessConfig cfg;
    cfg.mounts = {{"/opt/m", m}, {"/lib", m / "engine" / "sysroot_lib"}};
    std::string lib_path = "/opt/m/engine:/opt/m/ivonatts";
    std::function<void(pemu::Process&)> before_run;
    const fs::path stub = bundle_ / "common" / "tflite_stub";
    std::error_code ec;
    native_tflite_ = false;
    if (!tflite_library_.empty() && fs::exists(stub / "libtensorflowlite_c.so", ec)) {
        std::string berr;
        std::shared_ptr<tflb::Bridge> bridge = tflb::Bridge::load(tflite_library_, tflb::BridgeOptions{}, berr);
        if (bridge) {
            bridge_ = bridge;
            cfg.mounts.push_back({"/opt/tfl", stub});
            lib_path = "/opt/tfl:" + lib_path;
            before_run = [bridge](pemu::Process& p) {
                p.set_host_call_handler([bridge](uint32_t nr, const uint32_t a[7], pemu::GuestMemory& mem) {
                    return bridge->call(nr, a, mem);
                });
            };
            native_tflite_ = true;
            __android_log_print(ANDROID_LOG_INFO, kTag, "neural engine uses native TensorFlow Lite (%s)",
                                tflite_library_.c_str());
        } else {
            __android_log_print(ANDROID_LOG_WARN, kTag, "native TensorFlow Lite not used: %s", berr.c_str());
        }
    }
    cfg.env = {"LD_LIBRARY_PATH=" + lib_path};
    cfg.exe = "/opt/m/tools/tts_synth";
    cfg.argv = {cfg.exe, "/opt/m/engine/libtts_engine.so", "/opt/m/ivonatts", "--server"};
    auto w = std::make_shared<EngineWorker>("neural", cfg, before_run);
    if (!w->start(error)) return nullptr;
    return w;
}

std::shared_ptr<EngineWorker> AndroidEngines::make_ivona(std::string& error) {
    const fs::path k = bundle_ / "kindle_ivona_android";
    const fs::path files = state_dir_ / "ivona_files";
    std::error_code ec;
    fs::create_directories(files, ec);
    {
        std::ofstream csv(files / "ivona_pkgs.csv", std::ios::binary | std::ios::trunc);
        csv << "sv\n";
        for (const auto& v : voices_) {
            if (v.engine != Engine::Ivona) continue;
            csv << "com.ivona.tts.oem.voicebeta." << v.id << ";0;2;0;0;0;" << kIvonaVoiceDir << "/" << v.id << "/\n";
        }
        if (!csv) {
            error = "cannot write " + (files / "ivona_pkgs.csv").string();
            return nullptr;
        }
    }
    pemu::ProcessConfig cfg;
    cfg.mounts = {
        {"/system", k / "sysroot" / "system"},
        {"/etc", k / "sysroot" / "etc"},
        {kIvonaVoiceDir, k / "voices" / "tts" / "ivona"},
        {"/data/data/com.ivona.tts.oem/files", files},
        {"/opt/iv", k / "tools"},
    };
    cfg.env = {"LD_PRELOAD=/opt/iv/ivona_android_hooks.so", "LD_LIBRARY_PATH=/system/lib"};
    cfg.exe = "/opt/iv/ivona_android_synth";
    cfg.argv = {cfg.exe, "--server"};
    auto w = std::make_shared<EngineWorker>("ivona", cfg);
    if (!w->start(error)) return nullptr;
    return w;
}

std::shared_ptr<EngineWorker> AndroidEngines::engine_for(const std::string& voice_id, std::string& error) {
    const Voice* v = find(voice_id);
    if (!v) {
        error = "unknown voice " + voice_id;
        return nullptr;
    }
    std::lock_guard lock(engines_mu_);
    std::shared_ptr<EngineWorker>& slot = v->engine == Engine::Neural ? neural_ : ivona_;
    if (slot && slot->alive()) return slot;
    if (slot) __android_log_print(ANDROID_LOG_WARN, kTag, "%s engine stopped; starting it again", slot->name().c_str());
    slot = v->engine == Engine::Neural ? make_neural(error) : make_ivona(error);
    return slot;
}

void AndroidEngines::discard(const std::shared_ptr<EngineWorker>& eng) {
    std::lock_guard lock(engines_mu_);
    if (neural_ == eng) neural_.reset();
    if (ivona_ == eng) ivona_.reset();
}

std::string AndroidEngines::load(const std::string& voice_id) {
    std::string error;
    std::shared_ptr<EngineWorker> eng = engine_for(voice_id, error);
    if (!eng) return "ERR " + error;
    eng->claim();
    pollyhost::EngineLease req(eng);
    eng->send("LOAD\t" + voice_id + "\n");
    std::string line;
    if (!eng->read_line(line, kLoadTimeoutMs)) {
        req.reset();
        discard(eng);
        return "ERR engine did not answer";
    }
    if (line.rfind("LOADED ", 0) != 0) return line;
    // The JIT translates the engine's code on first use; one discarded sentence here means the
    // user's first utterance runs on code that is already translated.
    const std::string text = kWarmUpText;
    eng->send(speak_header(voice_id, 1.0, 1.0, text.size()) + text);
    std::string audio;
    int status = 0;
    if (!eng->read_line(audio, kLoadTimeoutMs) ||
        (audio.rfind("AUDIO ", 0) == 0 && !read_frames(*eng, [](const uint8_t*, size_t) {}, status))) {
        req.reset();
        discard(eng);
        return "ERR engine did not finish the warm-up sentence";
    }
    return line;
}

int AndroidEngines::speak(const std::string& voice_id, double rate, double pitch, const std::string& text,
                          AudioSink& sink, std::string& error) {
    stop_requested_ = false;
    std::shared_ptr<EngineWorker> eng = engine_for(voice_id, error);
    if (!eng) return kSpeakFailed;
    eng->claim();  // waits while a stopped utterance is still being drained
    pollyhost::EngineLease req(eng);
    {
        std::lock_guard a(active_mu_);
        if (stop_requested_) return kSpeakStopped;
        active_ = eng.get();
        stop_sent_ = false;
    }
    struct ClearActive {
        AndroidEngines* self;
        ~ClearActive() {
            std::lock_guard a(self->active_mu_);
            self->active_ = nullptr;
        }
    } clear_active{this};
    auto send_stop = [this] {
        std::lock_guard a(active_mu_);
        if (active_ && !stop_sent_) {
            active_->send("STOP\n");
            stop_sent_ = true;
        }
    };

    eng->send(speak_header(voice_id, rate, pitch, text.size()) + text);
    std::string line;
    if (!eng->read_line(line, kAudioTimeoutMs)) {
        error = "engine did not answer";
        req.reset();
        discard(eng);
        return kSpeakFailed;
    }
    if (line.rfind("ERR ", 0) == 0) {
        error = line.substr(4);
        return kSpeakFailed;
    }
    if (line.rfind("AUDIO ", 0) != 0) {
        error = "unexpected engine reply: " + line;
        req.reset();
        discard(eng);
        return kSpeakFailed;
    }
    const int sample_rate = std::atoi(line.c_str() + 6);
    bool forwarding = sink.start(sample_rate);
    if (!forwarding) send_stop();
    // Same trimming as polly_host: at most 5 ms of silence before the speech and 20 ms after.
    pollyhost::SilenceTrimmer trimmer(sample_rate > 0 ? sample_rate : 22050);
    std::vector<int16_t> pcm;
    std::vector<int16_t> out;
    auto deliver = [&] {
        if (forwarding && !out.empty() &&
            !sink.frame(reinterpret_cast<const uint8_t*>(out.data()), out.size() * sizeof(int16_t))) {
            forwarding = false;
            send_stop();
        }
        out.clear();
    };
    for (;;) {
        // On stop, return at once and let a background thread read the rest of the engine's
        // reply: the engine needs 100 ms or more to reach a point where it can stop.
        if (!forwarding || stop_requested_) {
            send_stop();
            pollyhost::drain_reply_in_background(std::move(req), kAudioTimeoutMs);
            return kSpeakStopped;
        }
        uint8_t hdr[4];
        bool got = false;
        for (int waited = 0; waited < kAudioTimeoutMs && !got; waited += kStopPollMs) {
            got = eng->read_exact(hdr, 4, kStopPollMs);
            if (!got && (stop_requested_ || !eng->alive())) break;
        }
        if (!got) {
            if (stop_requested_ && eng->alive()) continue;  // handled at the top of the loop
            error = "engine stopped answering";
            req.reset();
            discard(eng);
            return kSpeakEngineError;
        }
        const uint32_t n = le32(hdr);
        if (n == 0) break;
        pcm.resize(n / 2);
        if (!eng->read_exact(pcm.data(), n, kAudioTimeoutMs)) {
            error = "engine stopped answering";
            req.reset();
            discard(eng);
            return kSpeakEngineError;
        }
        trimmer.push(pcm.data(), pcm.size(), out);
        deliver();
    }
    trimmer.finish(out);
    deliver();
    std::string end;
    if (!eng->read_line(end, kAudioTimeoutMs) || end.rfind("END ", 0) != 0) {
        error = "engine stopped answering";
        req.reset();
        discard(eng);
        return kSpeakEngineError;
    }
    long samples = 0;
    int status = kSpeakEngineError;
    std::sscanf(end.c_str() + 4, "%ld %d", &samples, &status);
    if (!forwarding || stop_requested_) return kSpeakStopped;
    return status == kSpeakDone ? kSpeakDone : (status == kSpeakStopped ? kSpeakStopped : kSpeakEngineError);
}

void AndroidEngines::stop() {
    stop_requested_ = true;
    std::lock_guard a(active_mu_);
    if (active_ && !stop_sent_) {
        active_->send("STOP\n");
        stop_sent_ = true;
    }
}

}  // namespace pollyandroid
