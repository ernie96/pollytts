// The engines the host can run, created on first use, plus the voice list and LOAD handling.
#pragma once

#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "catalog.h"
#include "engine_worker.h"

namespace tflb {
class Bridge;
}

namespace pollyhost {

class HostEngines {
public:
    // bundles: voice folders, each laid out like bundle\ (madeleine_ntts\, kindle_ivona_android\,
    // common\) but possibly holding only some voices, e.g. one per installed voice package. When a
    // voice is in several, the first folder wins. tflite: native TensorFlow Lite library for the
    // neural engine; empty to emulate TFLite. copies: engine processes per engine (1 or 2). With 2,
    // speech that interrupts other speech goes to the idle copy while the busy one finishes the
    // work it had already started, which the engines cannot abandon quickly.
    HostEngines(std::vector<std::filesystem::path> bundles, std::filesystem::path tflite, int copies = 2);
    ~HostEngines();

    bool init(std::string& warnings);
    size_t voice_count() const { return voices_.size(); }
    const Voice* find(const std::string& id) const;

    std::string voices_reply() const;
    // "FOLDER <path>" per voice folder the host was started with, then "END".
    std::string folders_reply() const;
    // Full reply line(s) for a LOAD request.
    std::string load(const std::string& voice_id);
    // An idle engine copy for a voice, started (or restarted) if needed; waits while all copies
    // are busy. Empty lease with error on failure.
    EngineLease acquire(const std::string& voice_id, std::string& error);

private:
    std::shared_ptr<EngineWorker> make_neural(int copy, std::string& error);
    std::shared_ptr<EngineWorker> make_ivona(int copy, std::string& error);
    std::shared_ptr<EngineWorker> ensure(Engine e, int copy, std::string& error);
    void warm_up(EngineWorker& eng, const std::string& voice_id);

    // First bundle folder that contains `relative` (a file or folder), or empty.
    std::filesystem::path first_with(const std::filesystem::path& relative) const;

    std::vector<std::filesystem::path> bundles_;
    std::filesystem::path tflite_;
    std::vector<Voice> voices_;
    int copies_;
    std::mutex mu_;
    std::vector<std::shared_ptr<EngineWorker>> neural_;  // one slot per copy
    std::vector<std::shared_ptr<EngineWorker>> ivona_;
};

}  // namespace pollyhost
