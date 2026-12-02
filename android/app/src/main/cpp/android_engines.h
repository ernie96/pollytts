// The two engines on Android: catalog, lazy start, LOAD with warm-up, and streamed SPEAK with STOP.
// Same behaviour as host/src/server/host_engines.cpp, but with the writable state folder passed in
// (the app's files folder) and with SPEAK handled here instead of in a pipe server.
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "server/catalog.h"
#include "server/engine_worker.h"

namespace tflb {
class Bridge;
}

namespace pollyandroid {

// Receives one utterance's audio. Returning false asks the engine to stop.
class AudioSink {
public:
    virtual ~AudioSink() = default;
    virtual bool start(int sample_rate) = 0;
    virtual bool frame(const uint8_t* pcm, size_t bytes) = 0;
};

enum SpeakStatus : int {
    kSpeakDone = 0,
    kSpeakStopped = 1,
    kSpeakEngineError = 2,  // the engine failed part way; some audio may have been sent
    kSpeakFailed = -1,      // nothing was spoken; see error
};

class AndroidEngines {
public:
    // tflite_library: name or path of a native library exporting the TensorFlow Lite C API,
    // empty to run TensorFlow Lite emulated.
    AndroidEngines(std::filesystem::path bundle, std::filesystem::path state_dir, std::string tflite_library);
    ~AndroidEngines();
    AndroidEngines(const AndroidEngines&) = delete;
    AndroidEngines& operator=(const AndroidEngines&) = delete;

    // Reads the voice catalog. false when no voices were found (warnings says why).
    bool init(std::string& warnings);
    const std::vector<pollyhost::Voice>& voices() const { return voices_; }

    // Starts the voice's engine if needed, sends LOAD and speaks a discarded warm-up sentence.
    // Returns the engine's reply ("LOADED <id> <rate>") or "ERR <message>".
    std::string load(const std::string& voice_id);

    // Speaks text (plain UTF-8) and streams the audio into sink. Blocks until the utterance ends.
    int speak(const std::string& voice_id, double rate, double pitch, const std::string& text, AudioSink& sink,
              std::string& error);

    // Stops the utterance being spoken, from any thread. Returns at once.
    void stop();

    // Whether the neural engine runs TensorFlow Lite natively (known once it has started).
    bool native_tflite() const { return native_tflite_.load(); }

private:
    std::shared_ptr<pollyhost::EngineWorker> make_neural(std::string& error);
    std::shared_ptr<pollyhost::EngineWorker> make_ivona(std::string& error);
    std::shared_ptr<pollyhost::EngineWorker> engine_for(const std::string& voice_id, std::string& error);
    void discard(const std::shared_ptr<pollyhost::EngineWorker>& eng);
    const pollyhost::Voice* find(const std::string& id) const;

    std::filesystem::path bundle_;
    std::filesystem::path state_dir_;
    std::string tflite_library_;
    std::vector<pollyhost::Voice> voices_;

    std::mutex engines_mu_;
    std::shared_ptr<pollyhost::EngineWorker> neural_;
    std::shared_ptr<pollyhost::EngineWorker> ivona_;
    std::shared_ptr<tflb::Bridge> bridge_;
    std::atomic<bool> native_tflite_{false};

    // The engine streaming audio right now, so stop() can reach it.
    std::mutex active_mu_;
    pollyhost::EngineWorker* active_ = nullptr;
    bool stop_sent_ = false;
    std::atomic<bool> stop_requested_{false};
};

}  // namespace pollyandroid
