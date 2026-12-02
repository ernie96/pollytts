// polly_run: runs a 32-bit ARM Linux program under the emulator with stdin/stdout passed through,
// like qemu-arm. Used to test the engine workers before they move into the pipe host.
//
//   polly_run --mount /guest=C:\host\dir [--mount ...] [--env NAME=value] [--cwd /dir] [--strace]
//             -- /guest/path/to/program [args...]
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#endif

#include "../emu/process.h"
#ifdef POLLYTTS_HAVE_TFLITE_BRIDGE
#include "bridge.h"  // --tflite: native TensorFlow Lite for the guest stub
#endif

namespace {

void usage() {
    std::fprintf(stderr,
                 "usage: polly_run --mount /guest=HOSTDIR [--mount ...] [--env NAME=value] [--cwd /dir]\n"
                 "                 [--strace] [--tflite PATH\\tensorflowlite_c.dll] -- /guest/program [args...]\n");
}

void pump_stdin(std::shared_ptr<pemu::InputChannel> ch) {
#ifdef _WIN32
    // _read returns as soon as some bytes are available, unlike fread on a pipe.
    char buf[65536];
    for (;;) {
        int n = _read(_fileno(stdin), buf, sizeof(buf));
        if (n <= 0) break;
        ch->push(buf, static_cast<size_t>(n));
    }
#else
    char buf[65536];
    for (;;) {
        ssize_t n = read(0, buf, sizeof(buf));
        if (n <= 0) break;
        ch->push(buf, static_cast<size_t>(n));
    }
#endif
    ch->close();
}

}  // namespace

int main(int argc, char** argv) {
#ifdef _WIN32
    _setmode(_fileno(stdin), _O_BINARY);
    _setmode(_fileno(stdout), _O_BINARY);
#endif

    pemu::ProcessConfig cfg;
    std::string tflite_path;
    int i = 1;
    for (; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "--") {
            ++i;
            break;
        }
        if (a == "--mount" && i + 1 < argc) {
            std::string m = argv[++i];
            size_t eq = m.find('=');
            if (eq == std::string::npos) {
                usage();
                return 2;
            }
            cfg.mounts.push_back({m.substr(0, eq), pemu::utf8_path(m.substr(eq + 1))});
        } else if (a == "--env" && i + 1 < argc) {
            cfg.env.push_back(argv[++i]);
        } else if (a == "--cwd" && i + 1 < argc) {
            cfg.cwd = argv[++i];
        } else if (a == "--strace") {
            cfg.trace_syscalls = true;
        } else if (a == "--tflite" && i + 1 < argc) {
            tflite_path = argv[++i];
        } else {
            usage();
            return 2;
        }
    }
    if (i >= argc) {
        usage();
        return 2;
    }
    cfg.exe = argv[i];
    for (; i < argc; ++i) cfg.argv.push_back(argv[i]);
    cfg.on_stdout = [](const void* d, size_t n) {
        std::fwrite(d, 1, n, stdout);
        std::fflush(stdout);
    };
    cfg.on_stderr = [](const void* d, size_t n) {
        std::fwrite(d, 1, n, stderr);
        std::fflush(stderr);
    };
    cfg.stdin_channel = std::make_shared<pemu::InputChannel>();

    pemu::Process proc(cfg);
    std::string error;
    if (!proc.load(error)) {
        std::fprintf(stderr, "polly_run: %s\n", error.c_str());
        return 1;
    }
#ifdef POLLYTTS_HAVE_TFLITE_BRIDGE
    std::unique_ptr<tflb::Bridge> tflite;
    if (!tflite_path.empty()) {
        tflite = tflb::Bridge::load(tflite_path, {}, error);
        if (!tflite) {
            std::fprintf(stderr, "polly_run: %s\n", error.c_str());
            return 1;
        }
        proc.set_host_call_handler([b = tflite.get()](uint32_t nr, const uint32_t args[7], pemu::GuestMemory& mem) {
            return b->call(nr, args, mem);
        });
    }
#else
    if (!tflite_path.empty()) {
        std::fprintf(stderr, "polly_run: built without the TensorFlow Lite bridge; --tflite is not available\n");
        return 2;
    }
#endif
    std::thread(pump_stdin, cfg.stdin_channel).detach();
    int status = proc.run();
    std::fflush(stdout);
    return status;
}
