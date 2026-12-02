// iOS: TensorFlow Lite (the TensorFlowLiteC framework) is linked statically into the speech
// extension. The bridge (host/src/tflite_bridge/bridge.cpp, built with POLLYTTS_TFLITE_STATIC)
// asks for each C API function by name; this table answers with the linked function.
//
// The functions are declared here without their real parameter types: only their addresses are
// taken, and the bridge casts each one back to the right type. Referencing them here also keeps
// the linker from dropping them.
#include <cstring>

#define POLLY_TFLITE_FUNCTIONS(X)              \
    X(TfLiteInterpreterAllocateTensors)        \
    X(TfLiteInterpreterCreate)                 \
    X(TfLiteInterpreterDelete)                 \
    X(TfLiteInterpreterGetInputTensor)         \
    X(TfLiteInterpreterGetInputTensorCount)    \
    X(TfLiteInterpreterGetOutputTensor)        \
    X(TfLiteInterpreterGetOutputTensorCount)   \
    X(TfLiteInterpreterGetSignatureCount)      \
    X(TfLiteInterpreterGetSignatureKey)        \
    X(TfLiteInterpreterGetSignatureRunner)     \
    X(TfLiteInterpreterInvoke)                 \
    X(TfLiteInterpreterOptionsCreate)          \
    X(TfLiteInterpreterOptionsDelete)          \
    X(TfLiteInterpreterOptionsSetNumThreads)   \
    X(TfLiteInterpreterResizeInputTensor)      \
    X(TfLiteModelCreate)                       \
    X(TfLiteModelDelete)                       \
    X(TfLiteSignatureRunnerAllocateTensors)    \
    X(TfLiteSignatureRunnerDelete)             \
    X(TfLiteSignatureRunnerGetInputCount)      \
    X(TfLiteSignatureRunnerGetInputName)       \
    X(TfLiteSignatureRunnerGetInputTensor)     \
    X(TfLiteSignatureRunnerGetOutputCount)     \
    X(TfLiteSignatureRunnerGetOutputName)      \
    X(TfLiteSignatureRunnerGetOutputTensor)    \
    X(TfLiteSignatureRunnerInvoke)             \
    X(TfLiteSignatureRunnerResizeInputTensor)  \
    X(TfLiteTensorByteSize)                    \
    X(TfLiteTensorCopyFromBuffer)              \
    X(TfLiteTensorCopyToBuffer)                \
    X(TfLiteTensorDim)                         \
    X(TfLiteTensorName)                        \
    X(TfLiteTensorNumDims)

extern "C" {
#define POLLY_DECLARE(name) void name();
POLLY_TFLITE_FUNCTIONS(POLLY_DECLARE)
#undef POLLY_DECLARE

void* polly_tflite_static_symbol(const char* name) {
    struct Entry {
        const char* name;
        void (*fn)();
    };
    static const Entry kTable[] = {
#define POLLY_ENTRY(name) {#name, &name},
        POLLY_TFLITE_FUNCTIONS(POLLY_ENTRY)
#undef POLLY_ENTRY
    };
    for (const Entry& e : kTable) {
        if (std::strcmp(e.name, name) == 0) return reinterpret_cast<void*>(e.fn);
    }
    return nullptr;
}
}
