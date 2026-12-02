// Native TensorFlow Lite bridge: runs the TFLite C API calls made by the guest stub
// (bundle/common/tflite_stub, call numbers in tflite_calls.h) on a native TensorFlow Lite
// C library loaded at run time (tensorflowlite_c.dll on Windows, libtensorflowlite_c.so
// elsewhere). Only GuestMemory::read/write/read_u32/write_u32/read_cstr are used.
#pragma once

#include <cstdint>
#include <memory>
#include <string>

#include "emu/guest_memory.h"

namespace tflb {

// Library name meaning "TensorFlow Lite is linked into this program" (builds with
// POLLYTTS_TFLITE_STATIC, i.e. iOS). Other builds treat it as an ordinary file name.
inline constexpr char kLinkedLibrary[] = "<linked>";

struct BridgeOptions {
    // Overrides the guest's TfLiteInterpreterOptionsSetNumThreads value when > 0.
    // Bridge::load fills it from POLLYTTS_TFLITE_THREADS if the caller left it at 0.
    int num_threads_override = 0;
    // Prints every call and its result to stderr (also POLLYTTS_TFLITE_TRACE=1).
    bool trace = false;
};

class Bridge {
public:
    // Loads the native library and resolves the 32 functions. Returns nullptr and sets
    // error on failure.
    static std::unique_ptr<Bridge> load(const std::string& library_path, BridgeOptions options,
                                        std::string& error);
    ~Bridge();
    Bridge(const Bridge&) = delete;
    Bridge& operator=(const Bridge&) = delete;

    // Handles one guest call. number is the full system call number (TFLB_CALL_BASE + n);
    // args are r0..r6. Never throws; invalid input gives the error value of the call.
    uint32_t call(uint32_t number, const uint32_t args[7], pemu::GuestMemory& mem);

private:
    struct Impl;
    explicit Bridge(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
};

}  // namespace tflb
