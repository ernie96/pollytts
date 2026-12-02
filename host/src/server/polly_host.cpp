// polly_host: serves docs/PROTOCOL.md on \\.\pipe\pollytts and runs the engines in-process.
//
//   polly_host [--bundle DIR]... [--cpu dynarmic|unicorn] [--tflite tensorflowlite_c.dll] [--idle-exit SECONDS]
//
// --bundle may be given several times (one voice folder each); find_bundles has the default.
// Only one host runs per user session; a second copy exits at once.
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <timeapi.h>
#pragma comment(lib, "winmm.lib")

#include <io.h>
#include <share.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <deque>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "catalog.h"
#include "engine_worker.h"
#include "host_engines.h"
#include "silence_trim.h"

namespace fs = std::filesystem;
using namespace pollyhost;

namespace {

// Pipe name; --pipe changes it so tests can run next to the host NVDA is using.
std::wstring g_pipe_name = L"\\\\.\\pipe\\pollytts";
constexpr char kGreeting[] = "READY pollytts 1\n";
constexpr size_t kMaxTextBytes = 1024 * 1024;
constexpr DWORD kPipeBuffer = 64 * 1024;
constexpr int kEngineReplyTimeoutMs = 60000;
constexpr uint32_t kMaxFrameBytes = 16 * 1024 * 1024;

// Overlapped pipe I/O so one thread can read (waiting for STOP) while another writes audio.
class PipeConn {
public:
    explicit PipeConn(HANDLE h) : h_(h) {}
    ~PipeConn() {
        FlushFileBuffers(h_);
        DisconnectNamedPipe(h_);
        CloseHandle(h_);
    }
    bool read_some(void* dst, DWORD n, DWORD& got) { return io(false, dst, n, got); }
    bool write_all(const void* src, size_t n) {
        std::lock_guard lock(write_mu_);
        const auto* p = static_cast<const uint8_t*>(src);
        while (n > 0) {
            DWORD done = 0;
            if (!io(true, const_cast<uint8_t*>(p), static_cast<DWORD>(n), done) || done == 0) return false;
            p += done;
            n -= done;
        }
        return true;
    }
    bool write_str(const std::string& s) { return write_all(s.data(), s.size()); }

private:
    bool io(bool write, void* buf, DWORD n, DWORD& done) {
        OVERLAPPED ov{};
        ov.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        BOOL ok = write ? WriteFile(h_, buf, n, nullptr, &ov) : ReadFile(h_, buf, n, nullptr, &ov);
        if (!ok && GetLastError() != ERROR_IO_PENDING) {
            CloseHandle(ov.hEvent);
            return false;
        }
        ok = GetOverlappedResult(h_, &ov, &done, TRUE);
        CloseHandle(ov.hEvent);
        return ok && (write || done > 0);
    }
    HANDLE h_;
    std::mutex write_mu_;
};

// Buffered request reader over a PipeConn.
class Reader {
public:
    explicit Reader(PipeConn& c) : c_(c) {}
    bool line(std::string& out) {
        for (;;) {
            size_t nl = buf_.find('\n');
            if (nl != std::string::npos) {
                out = buf_.substr(0, nl);
                buf_.erase(0, nl + 1);
                if (!out.empty() && out.back() == '\r') out.pop_back();
                return true;
            }
            if (!fill()) return false;
        }
    }
    bool exact(std::string& out, size_t n) {
        while (buf_.size() < n) {
            if (!fill()) return false;
        }
        out = buf_.substr(0, n);
        buf_.erase(0, n);
        return true;
    }

private:
    bool fill() {
        char tmp[8192];
        DWORD got = 0;
        if (!c_.read_some(tmp, sizeof(tmp), got)) return false;
        buf_.append(tmp, got);
        return true;
    }
    PipeConn& c_;
    std::string buf_;
};

struct Request {
    std::string header;
    std::string body;
};

class Host {
public:
    Host(std::vector<fs::path> bundles, fs::path tflite, int copies)
        : engines_(std::move(bundles), std::move(tflite), copies) {}
    bool init(std::string& warnings) { return engines_.init(warnings); }
    std::atomic<int> clients{0};
    std::atomic<int64_t> last_activity_ms{0};
    bool trim_silence = true;  // --keep-silence turns it off
    HostEngines engines_;
};

int64_t now_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch()).count();
}

// Runs one SPEAK against an engine; forwards the reply to the client. STOP is sent by the reader
// thread through `active`. Returns false if the client connection broke (the engine is drained).
struct StopState {
    std::mutex mu;
    EngineWorker* active = nullptr;  // engine streaming this client's SPEAK
    bool speaking = false;           // a SPEAK is taken off the queue and not finished
    bool pending = false;            // STOP arrived before the engine was started
    bool stopped = false;            // STOP was sent to `active`
};

constexpr int kStopPollMs = 5;  // how often a waiting SPEAK checks for STOP


bool run_speak(EngineLease lease, PipeConn& conn, const Request& rq, StopState& st, bool trim) {
    EngineWorker& eng = *lease.get();
    eng.send(rq.header + "\n");
    eng.send(rq.body);
    {
        std::lock_guard lock(st.mu);
        st.active = &eng;
        st.stopped = st.pending;
        if (st.pending) eng.send("STOP\n");
        st.pending = false;
    }
    auto finish = [&] {
        std::lock_guard lock(st.mu);
        st.active = nullptr;
        st.stopped = false;
    };
    auto stop_sent = [&] {
        std::lock_guard lock(st.mu);
        return st.stopped;
    };

    bool client_ok = true;
    auto forward = [&](const void* d, size_t n) {
        if (client_ok && !conn.write_all(d, n)) {
            client_ok = false;
            eng.send("STOP\n");  // nobody is listening; finish the engine reply quickly
        }
    };
    std::string line;
    if (!eng.read_line(line, kEngineReplyTimeoutMs)) {
        finish();
        forward("ERR engine did not answer\n", 26);
        return client_ok;
    }
    forward((line + "\n").data(), line.size() + 1);
    if (line.rfind("AUDIO ", 0) == 0) {
        const int sample_rate = std::atoi(line.c_str() + 6);
        std::optional<SilenceTrimmer> trimmer;
        if (trim && sample_rate > 0) trimmer.emplace(sample_rate);
        uint64_t sent_samples = 0;
        std::vector<uint8_t> frame;
        std::vector<int16_t> pcm;
        std::vector<int16_t> out;
        // Sends `out` as one frame (nothing if empty).
        auto send_out = [&] {
            if (out.empty()) return;
            const uint32_t bytes = static_cast<uint32_t>(out.size() * 2);
            uint8_t hdr[4] = {uint8_t(bytes), uint8_t(bytes >> 8), uint8_t(bytes >> 16), uint8_t(bytes >> 24)};
            forward(hdr, 4);
            forward(out.data(), bytes);
            sent_samples += out.size();
            out.clear();
        };
        bool ended = false;
        bool abandoned = false;
        for (;;) {
            // After a STOP the client is answered at once; the engine may need 100 ms or more to
            // get to a point where it can stop, and its remaining output is read in the background.
            if (stop_sent()) {
                abandoned = true;
                break;
            }
            uint8_t hdr[4];
            bool got = false;
            for (int waited = 0; waited < kEngineReplyTimeoutMs; waited += kStopPollMs) {
                if ((got = eng.read_exact(hdr, 4, kStopPollMs))) break;
                if (stop_sent() || !eng.alive()) break;
            }
            if (!got) {
                abandoned = stop_sent() && eng.alive();
                break;
            }
            uint32_t n = uint32_t(hdr[0]) | (uint32_t(hdr[1]) << 8) | (uint32_t(hdr[2]) << 16) | (uint32_t(hdr[3]) << 24);
            if (n > kMaxFrameBytes) break;
            if (n == 0) {
                ended = true;
                break;
            }
            if (!trimmer) {
                frame.resize(4 + n);
                std::copy(hdr, hdr + 4, frame.begin());
                if (!eng.read_exact(frame.data() + 4, n, kEngineReplyTimeoutMs)) break;
                forward(frame.data(), frame.size());
                sent_samples += n / 2;
                continue;
            }
            // Engines send whole 16-bit samples per frame.
            pcm.resize(n / 2);
            if (!eng.read_exact(pcm.data(), n, kEngineReplyTimeoutMs)) break;
            trimmer->push(pcm.data(), pcm.size(), out);
            send_out();
        }
        if (abandoned) {
            finish();
            forward("\0\0\0\0", 4);
            std::string end = "END " + std::to_string(sent_samples) + " 1\n";
            forward(end.data(), end.size());
            drain_reply_in_background(std::move(lease), kEngineReplyTimeoutMs);
            return client_ok;
        }
        if (!ended) {
            finish();
            eng.mark_broken();
            return client_ok;  // engine broke off; the client sees the connection end mid-reply
        }
        if (trimmer) {
            trimmer->finish(out);
            send_out();
        }
        forward("\0\0\0\0", 4);
        if (eng.read_line(line, kEngineReplyTimeoutMs)) {
            if (trimmer && line.rfind("END ", 0) == 0) {
                // END <samples> <status>: report the samples actually sent.
                const size_t status_at = line.find(' ', 4);
                line = "END " + std::to_string(sent_samples) +
                       (status_at == std::string::npos ? std::string() : line.substr(status_at));
            }
            forward((line + "\n").data(), line.size() + 1);
        }
    }
    finish();
    return client_ok;
}

void serve_client(Host& host, HANDLE pipe) {
    PipeConn conn(pipe);
    ++host.clients;
    host.last_activity_ms = now_ms();
    conn.write_str(kGreeting);

    std::mutex q_mu;
    std::condition_variable q_cv;
    std::deque<Request> queue;
    bool closed = false;
    StopState stop;

    std::thread reader([&] {
        Reader rd(conn);
        std::string line;
        while (rd.line(line)) {
            host.last_activity_ms = now_ms();
            if (line == "STOP") {
                std::lock_guard qlock(q_mu);
                std::lock_guard lock(stop.mu);
                if (stop.active) {
                    if (!stop.stopped) stop.active->send("STOP\n");
                    stop.stopped = true;
                } else if (stop.speaking || !queue.empty()) {
                    stop.pending = true;
                }
                continue;
            }
            if (line == "QUIT") break;
            Request rq{line, {}};
            size_t tabs = static_cast<size_t>(std::count(line.begin(), line.end(), '\t'));
            if (tabs == 6) {
                size_t len = std::strtoul(line.substr(line.find_last_of('\t') + 1).c_str(), nullptr, 10);
                if (len > kMaxTextBytes || !rd.exact(rq.body, len)) break;
            }
            std::lock_guard lock(q_mu);
            queue.push_back(std::move(rq));
            q_cv.notify_one();
        }
        std::lock_guard lock(q_mu);
        closed = true;
        q_cv.notify_one();
    });

    for (;;) {
        Request rq;
        {
            std::unique_lock lock(q_mu);
            q_cv.wait(lock, [&] { return !queue.empty() || closed; });
            if (queue.empty()) break;
            rq = std::move(queue.front());
            queue.pop_front();
            std::lock_guard slock(stop.mu);
            stop.speaking = std::count(rq.header.begin(), rq.header.end(), '\t') == 6;
        }
        bool ok = true;
        const std::string& h = rq.header;
        if (h == "VOICES") {
            ok = conn.write_str(host.engines_.voices_reply());
        } else if (h == "FOLDERS") {
            ok = conn.write_str(host.engines_.folders_reply());
        } else if (h == "EXIT") {
            // A client that knows of voice folders this host was not started with asks it to quit,
            // then starts a new one. Refused while anyone else is connected.
            if (host.clients == 1) {
                conn.write_str("BYE\n");
                std::fprintf(stderr, "polly_host: exiting on request\n");
                std::exit(0);
            }
            ok = conn.write_str("ERR other clients are connected\n");
        } else if (h.rfind("LOAD\t", 0) == 0) {
            ok = conn.write_str(host.engines_.load(h.substr(5)));
        } else if (std::count(h.begin(), h.end(), '\t') == 6) {
            std::string err;
            EngineLease lease = host.engines_.acquire(h.substr(0, h.find('\t')), err);
            ok = lease ? run_speak(std::move(lease), conn, rq, stop, host.trim_silence) : conn.write_str("ERR " + err + "\n");
        } else if (!h.empty()) {
            ok = conn.write_str("ERR unknown request\n");
        }
        {
            std::lock_guard slock(stop.mu);
            stop.speaking = false;
            stop.pending = false;
        }
        if (!ok) break;
    }
    CancelIoEx(pipe, nullptr);
    reader.join();
    --host.clients;
    host.last_activity_ms = now_ms();
}

// The voice folders: %POLLYTTS_BUNDLE% (several separated by ';'), else the lines of
// bundle_path.txt next to the program, else a "bundle" folder next to the executable or in one of
// its parent folders (the development layout keeps the host in host\build and voices in bundle\).
std::vector<fs::path> find_bundles(const fs::path& exe_dir) {
    std::vector<fs::path> out;
    wchar_t env[4096];
    DWORD n = GetEnvironmentVariableW(L"POLLYTTS_BUNDLE", env, 4096);
    if (n > 0 && n < 4096) {
        std::wstring list(env, n);
        size_t start = 0;
        while (start <= list.size()) {
            size_t end = list.find(L';', start);
            if (end == std::wstring::npos) end = list.size();
            if (end > start) out.emplace_back(list.substr(start, end - start));
            start = end + 1;
        }
        if (!out.empty()) return out;
    }
    std::error_code ec;
    // bundle_path.txt next to the program: one folder per line (UTF-8). Written by the NVDA add-on,
    // which lists the voice folders of every installed Polly TTS voice package.
    if (std::ifstream f(exe_dir / "bundle_path.txt"); f) {
        std::string line;
        bool first = true;
        while (std::getline(f, line)) {
            if (first && line.size() >= 3 && static_cast<unsigned char>(line[0]) == 0xEF) line.erase(0, 3);  // BOM
            first = false;
            while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
            if (!line.empty()) out.emplace_back(std::u8string(line.begin(), line.end()));
        }
        if (!out.empty()) return out;
    }
    fs::path dir = exe_dir;
    for (int up = 0; up < 4 && !dir.empty(); ++up) {
        fs::path candidate = dir / "bundle";
        if (fs::exists(candidate / "madeleine_ntts", ec) || fs::exists(candidate / "kindle_ivona_android", ec)) {
            return {candidate};
        }
        if (dir == dir.parent_path()) break;
        dir = dir.parent_path();
    }
    return {exe_dir / "bundle"};
}

HANDLE create_pipe(bool first) {
    DWORD open_mode = PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED | (first ? FILE_FLAG_FIRST_PIPE_INSTANCE : 0);
    return CreateNamedPipeW(g_pipe_name.c_str(), open_mode, PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
                            PIPE_UNLIMITED_INSTANCES, kPipeBuffer, kPipeBuffer, 0, nullptr);
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    wchar_t exe_buf[MAX_PATH];
    GetModuleFileNameW(nullptr, exe_buf, MAX_PATH);
    fs::path exe_dir = fs::path(exe_buf).parent_path();
    std::vector<fs::path> bundles;
    fs::path tflite = exe_dir / "tensorflowlite_c.dll";
    std::wstring cpu = L"dynarmic";
    int idle_exit_s = 0;
    std::wstring log_path;
    bool keep_silence = false;
    int engine_copies = 2;
    bool plain_scheduling = false;
    for (int i = 1; i < argc; ++i) {
        std::wstring a = argv[i];
        if (a == L"--bundle" && i + 1 < argc) bundles.emplace_back(argv[++i]);
        else if (a == L"--tflite" && i + 1 < argc) tflite = argv[++i];
        else if (a == L"--cpu" && i + 1 < argc) cpu = argv[++i];
        else if (a == L"--idle-exit" && i + 1 < argc) idle_exit_s = _wtoi(argv[++i]);
        else if (a == L"--log" && i + 1 < argc) log_path = argv[++i];
        else if (a == L"--keep-silence") keep_silence = true;
        else if (a == L"--engine-copies" && i + 1 < argc) engine_copies = _wtoi(argv[++i]);
        else if (a == L"--pipe" && i + 1 < argc) g_pipe_name = std::wstring(L"\\\\.\\pipe\\") + argv[++i];
        else if (a == L"--plain-scheduling") plain_scheduling = true;
        else {
            std::fprintf(stderr, "usage: polly_host [--bundle DIR]... [--cpu dynarmic|unicorn] [--tflite DLL] [--idle-exit SECONDS] [--log FILE] [--keep-silence] [--pipe NAME] [--engine-copies 1|2] [--plain-scheduling]\n");
            return 2;
        }
    }
    if (!plain_scheduling) {
        // Engine threads that sleep briefly are woken by Windows timers, which tick every 15.6 ms
        // unless a program asks for finer ones; speech waits on those wake-ups. Above-normal
        // priority keeps speech prompt while other programs keep the processor busy.
        timeBeginPeriod(1);
        SetPriorityClass(GetCurrentProcess(), ABOVE_NORMAL_PRIORITY_CLASS);
    }
    if (!log_path.empty()) {
        // Started hidden by the NVDA add-on or a SAPI voice: stderr goes nowhere, so keep a log.
        std::error_code ec;
        fs::create_directories(fs::path(log_path).parent_path(), ec);
        // Opened shared so the log can be read while the host is running.
        if (FILE* f = _wfsopen(log_path.c_str(), L"w", _SH_DENYNO)) {
            _dup2(_fileno(f), _fileno(stderr));
            std::setvbuf(stderr, nullptr, _IONBF, 0);
        }
    }
    SetEnvironmentVariableW(L"PEMU_CPU", cpu.c_str());
    _wputenv_s(L"PEMU_CPU", cpu.c_str());

    HANDLE first = create_pipe(true);
    if (first == INVALID_HANDLE_VALUE) {
        std::fprintf(stderr, "polly_host: another host is already serving the pipe\n");
        return 0;
    }
    if (bundles.empty()) bundles = find_bundles(exe_dir);
    Host host(bundles, fs::exists(tflite) ? tflite : fs::path(), engine_copies);
    host.trim_silence = !keep_silence;
    std::string warnings;
    if (!host.init(warnings)) {
        std::fprintf(stderr, "polly_host: %s", warnings.c_str());
        CloseHandle(first);
        return 1;
    }
    if (!warnings.empty()) std::fprintf(stderr, "polly_host: %s", warnings.c_str());
    std::fprintf(stderr, "polly_host: %zu voices, cpu %ls, listening\n", host.engines_.voice_count(), cpu.c_str());
    host.last_activity_ms = now_ms();

    if (idle_exit_s > 0) {
        std::thread([&host, idle_exit_s] {
            for (;;) {
                std::this_thread::sleep_for(std::chrono::seconds(5));
                if (host.clients == 0 && now_ms() - host.last_activity_ms > int64_t(idle_exit_s) * 1000) {
                    std::fprintf(stderr, "polly_host: idle, exiting\n");
                    std::exit(0);
                }
            }
        }).detach();
    }

    HANDLE pipe = first;
    for (;;) {
        OVERLAPPED ov{};
        ov.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        BOOL connected = ConnectNamedPipe(pipe, &ov);
        DWORD err = GetLastError();
        if (!connected && err == ERROR_IO_PENDING) {
            DWORD dummy = 0;
            connected = GetOverlappedResult(pipe, &ov, &dummy, TRUE);
        } else if (!connected && err == ERROR_PIPE_CONNECTED) {
            connected = TRUE;
        }
        CloseHandle(ov.hEvent);
        if (connected) {
            std::thread(serve_client, std::ref(host), pipe).detach();
        } else {
            CloseHandle(pipe);
        }
        pipe = create_pipe(false);
        if (pipe == INVALID_HANDLE_VALUE) {
            std::fprintf(stderr, "polly_host: cannot create pipe instance (%lu)\n", GetLastError());
            return 1;
        }
    }
}
