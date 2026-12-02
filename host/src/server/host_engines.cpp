#include "host_engines.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <thread>

#include "emu/vfs.h"

#ifdef POLLYHOST_HAVE_TFLITE
#include "tflite_bridge/bridge.h"
#endif

namespace pollyhost {

namespace fs = std::filesystem;

namespace {

constexpr int kLoadTimeoutMs = 60000;
constexpr char kIvonaVoiceDir[] = "/data/securedStorageLocation/com.amazon.providers.contentsupport/tts/ivona";

// Writable folder for Ivona's package list (ivona_pkgs.csv), under %LOCALAPPDATA%\PollyTTS.
fs::path state_dir() {
    const char* local = std::getenv("LOCALAPPDATA");
    fs::path base = local ? fs::path(local) : fs::temp_directory_path();
    return base / "PollyTTS";
}

}  // namespace

HostEngines::HostEngines(std::vector<fs::path> bundles, fs::path tflite, int copies)
    : bundles_(std::move(bundles)), tflite_(std::move(tflite)), copies_(copies < 1 ? 1 : copies > 2 ? 2 : copies),
      neural_(static_cast<size_t>(copies_)), ivona_(static_cast<size_t>(copies_)) {}

HostEngines::~HostEngines() = default;

bool HostEngines::init(std::string& warnings) {
    for (const auto& root : bundles_) {
        for (auto& v : load_catalog(root, warnings)) {
            if (!find(v.id)) voices_.push_back(std::move(v));
        }
    }
    if (voices_.empty()) {
        warnings += "no voices found in";
        for (const auto& root : bundles_) warnings += " \"" + root.string() + "\"";
        warnings += "\n";
    }
    return !voices_.empty();
}

fs::path HostEngines::first_with(const fs::path& relative) const {
    std::error_code ec;
    for (const auto& root : bundles_) {
        if (fs::exists(root / relative, ec)) return root;
    }
    return {};
}

const Voice* HostEngines::find(const std::string& id) const {
    for (const auto& v : voices_) {
        if (v.id == id) return &v;
    }
    return nullptr;
}

std::string HostEngines::voices_reply() const {
    std::string out;
    for (const auto& v : voices_) {
        out += "VOICE " + v.id + "\t" + (v.engine == Engine::Neural ? "neural" : "ivona") + "\t" + v.language +
               "\t" + v.gender + "\t" + std::to_string(v.sample_rate) + "\t" + v.name + "\n";
    }
    return out + "END\n";
}

std::string HostEngines::folders_reply() const {
    std::string out;
    for (const auto& root : bundles_) out += "FOLDER " + pemu::path_utf8(root) + "\n";
    return out + "END\n";
}

std::shared_ptr<EngineWorker> HostEngines::make_neural(int copy, std::string& error) {
    const fs::path base = first_with(fs::path("madeleine_ntts") / "tools" / "tts_synth");
    if (base.empty()) {
        error = "the neural engine files (madeleine_ntts\\tools) are not in any voice folder";
        return nullptr;
    }
    const fs::path m = base / "madeleine_ntts";
    pemu::ProcessConfig cfg;
    cfg.mounts = {{"/opt/m", m}, {"/lib", m / "engine" / "sysroot_lib"}};
    // Voice files from the other folders are mounted one by one into /opt/m/ivonatts; the engine
    // opens them by name and does not list the folder.
    std::error_code ec;
    for (const auto& root : bundles_) {
        const fs::path dir = root / "madeleine_ntts" / "ivonatts";
        if (root == base || !fs::is_directory(dir, ec)) continue;
        for (const auto& e : fs::recursive_directory_iterator(dir, ec)) {
            if (!e.is_regular_file(ec)) continue;
            const fs::path rel = fs::relative(e.path(), dir, ec);
            if (fs::exists(m / "ivonatts" / rel, ec)) continue;
            std::string guest = "/opt/m/ivonatts/" + pemu::path_utf8(rel);
            std::replace(guest.begin(), guest.end(), '\\', '/');
            bool taken = false;
            for (const auto& mnt : cfg.mounts) taken = taken || mnt.guest == guest;
            if (!taken) cfg.mounts.push_back({guest, e.path()});
        }
    }
    std::string lib_path = "/opt/m/engine:/opt/m/ivonatts";
    std::function<void(pemu::Process&)> before_run;
#ifdef POLLYHOST_HAVE_TFLITE
    const fs::path stub_root = first_with(fs::path("common") / "tflite_stub" / "libtensorflowlite_c.so");
    const fs::path stub = (stub_root.empty() ? base : stub_root) / "common" / "tflite_stub";
    if (!tflite_.empty() && fs::exists(stub / "libtensorflowlite_c.so")) {
        tflb::BridgeOptions opts;
        std::string berr;
        // One bridge per engine copy: each keeps its own table of the guest's TFLite objects.
        std::shared_ptr<tflb::Bridge> bridge = tflb::Bridge::load(tflite_.string(), opts, berr);
        if (bridge) {
            cfg.mounts.push_back({"/opt/tfl", stub});
            lib_path = "/opt/tfl:" + lib_path;
            before_run = [bridge](pemu::Process& p) {
                p.set_host_call_handler([bridge](uint32_t nr, const uint32_t a[7], pemu::GuestMemory& mem) {
                    return bridge->call(nr, a, mem);
                });
            };
            std::fprintf(stderr, "polly_host: neural engine uses native TensorFlow Lite (%s)\n", tflite_.string().c_str());
        } else {
            std::fprintf(stderr, "polly_host: native TensorFlow Lite not used: %s\n", berr.c_str());
        }
    }
#endif
    cfg.env = {"LD_LIBRARY_PATH=" + lib_path};
    cfg.exe = "/opt/m/tools/tts_synth";
    cfg.argv = {cfg.exe, "/opt/m/engine/libtts_engine.so", "/opt/m/ivonatts", "--server"};
    auto w = std::make_shared<EngineWorker>(copy ? "neural-" + std::to_string(copy + 1) : "neural", cfg, before_run);
    if (!w->start(error)) return nullptr;
    return w;
}

std::shared_ptr<EngineWorker> HostEngines::make_ivona(int copy, std::string& error) {
    const fs::path base = first_with(fs::path("kindle_ivona_android") / "tools" / "ivona_android_synth");
    if (base.empty()) {
        error = "the Ivona engine files (kindle_ivona_android\\tools) are not in any voice folder";
        return nullptr;
    }
    const fs::path k = base / "kindle_ivona_android";
    // Each copy gets its own writable folder: the engine may keep files there.
    const fs::path files = state_dir() / (copy ? "ivona_files_" + std::to_string(copy + 1) : "ivona_files");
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
    // Each voice folder is mounted from the bundle it was found in.
    for (const auto& v : voices_) {
        if (v.engine != Engine::Ivona) continue;
        cfg.mounts.push_back({std::string(kIvonaVoiceDir) + "/" + v.id,
                              v.root / "kindle_ivona_android" / "voices" / "tts" / "ivona" / v.id});
    }
    cfg.env = {"LD_PRELOAD=/opt/iv/ivona_android_hooks.so", "LD_LIBRARY_PATH=/system/lib"};
    cfg.exe = "/opt/iv/ivona_android_synth";
    cfg.argv = {cfg.exe, "--server"};
    auto w = std::make_shared<EngineWorker>(copy ? "ivona-" + std::to_string(copy + 1) : "ivona", cfg);
    if (!w->start(error)) return nullptr;
    return w;
}

std::shared_ptr<EngineWorker> HostEngines::ensure(Engine e, int copy, std::string& error) {
    std::lock_guard lock(mu_);
    std::shared_ptr<EngineWorker>& slot = (e == Engine::Neural ? neural_ : ivona_)[static_cast<size_t>(copy)];
    if (slot && slot->alive()) return slot;
    if (slot) std::fprintf(stderr, "polly_host: %s engine stopped; starting it again\n", slot->name().c_str());
    // A replaced engine stays alive until the last lease on it (e.g. a background drain) ends.
    slot = e == Engine::Neural ? make_neural(copy, error) : make_ivona(copy, error);
    return slot;
}

EngineLease HostEngines::acquire(const std::string& voice_id, std::string& error) {
    const Voice* v = find(voice_id);
    if (!v) {
        error = "unknown voice " + voice_id;
        return {};
    }
    constexpr int kWaitMs = 60000;
    for (int waited = 0; waited < kWaitMs; ++waited) {
        // Copy 1 when it is free, so the second copy only serves speech that interrupted the first.
        for (int copy = 0; copy < copies_; ++copy) {
            std::string err;
            std::shared_ptr<EngineWorker> w = ensure(v->engine, copy, err);
            if (!w) {
                if (copy == 0) {
                    error = err;
                    return {};
                }
                continue;  // the second copy failed to start; keep using the first
            }
            if (w->try_claim()) return EngineLease(std::move(w));
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    error = "engine busy";
    return {};
}

std::string HostEngines::load(const std::string& voice_id) {
    const Voice* v = find(voice_id);
    if (!v) return "ERR unknown voice " + voice_id + "\n";
    // Every copy loads the voice (in parallel) so whichever is free can speak it at once.
    std::vector<std::string> replies(static_cast<size_t>(copies_));
    std::vector<std::thread> threads;
    for (int copy = 0; copy < copies_; ++copy) {
        threads.emplace_back([this, v, copy, &voice_id, &reply = replies[static_cast<size_t>(copy)]] {
            std::string error;
            std::shared_ptr<EngineWorker> eng = ensure(v->engine, copy, error);
            if (!eng) {
                reply = "ERR " + error + "\n";
                return;
            }
            eng->claim();
            EngineLease lease(eng);
            eng->send("LOAD\t" + voice_id + "\n");
            std::string line;
            if (!eng->read_line(line, kLoadTimeoutMs)) {
                eng->mark_broken();
                reply = "ERR engine did not answer\n";
                return;
            }
            if (line.rfind("LOADED ", 0) == 0) warm_up(*eng, voice_id);
            reply = line + "\n";
        });
    }
    for (auto& t : threads) t.join();
    return replies[0];
}

void HostEngines::warm_up(EngineWorker& eng, const std::string& voice_id) {
    // The JIT translates the engine's code on first use; speaking one sentence here means the
    // user's first utterance runs on already-translated code. The audio is discarded.
    static const std::string kText =
        "Warming up: File menu, 3 items. Is it 10:45? Yes! Read 1,250 words, e.g. 42%.";
    eng.send(voice_id + "\t1\t1\t1\t0\t-\t" + std::to_string(kText.size()) + "\n" + kText);
    std::string line;
    if (!eng.read_line(line, kLoadTimeoutMs) || line.rfind("AUDIO ", 0) != 0) return;
    std::vector<uint8_t> buf;
    for (;;) {
        uint8_t hdr[4];
        if (!eng.read_exact(hdr, 4, kLoadTimeoutMs)) return;
        uint32_t n = uint32_t(hdr[0]) | (uint32_t(hdr[1]) << 8) | (uint32_t(hdr[2]) << 16) | (uint32_t(hdr[3]) << 24);
        if (n == 0) break;
        buf.resize(n);
        if (!eng.read_exact(buf.data(), n, kLoadTimeoutMs)) return;
    }
    eng.read_line(line, kLoadTimeoutMs);  // END
}

}  // namespace pollyhost
