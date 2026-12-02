// Native TensorFlow Lite bridge; see bridge.h and bundle/common/tflite_stub/tflite_calls.h.
#include "bridge.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <mutex>
#include <unordered_map>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <dlfcn.h>
#endif

#include "tflite_calls.h"

#ifdef POLLYTTS_TFLITE_STATIC
// TensorFlow Lite linked into the program (iOS cannot load app code with dlopen from a path the
// way the other builds do); returns the address of a C API function by name. See
// ios/core/tflite_static.cpp.
extern "C" void* polly_tflite_static_symbol(const char* name);
#endif

namespace tflb {
namespace {

// The TFLite C API types, as far as the bridge needs them (all opaque here).
struct TfLiteModel;
struct TfLiteInterpreterOptions;
struct TfLiteInterpreter;
struct TfLiteSignatureRunner;
struct TfLiteTensor;
using TfLiteStatus = int;  // enum in c_api_types.h; kTfLiteOk = 0
constexpr uint32_t kStatusError = 1;

// Limits on what the guest may ask for (a 32-bit guest cannot really exceed most of them).
constexpr uint32_t kMaxModelBytes = 512u << 20;
constexpr uint32_t kMaxTensorBytes = 512u << 20;
constexpr int32_t kMaxDims = 16;
constexpr size_t kMaxGuestString = 1024;
constexpr uint32_t kMaxSerial = 0x00ffffff;

struct Api {
#define TFLB_FN(ret, name, ...) ret (*name)(__VA_ARGS__) = nullptr;
    TFLB_FN(TfLiteStatus, TfLiteInterpreterAllocateTensors, TfLiteInterpreter*)
    TFLB_FN(TfLiteInterpreter*, TfLiteInterpreterCreate, const TfLiteModel*, const TfLiteInterpreterOptions*)
    TFLB_FN(void, TfLiteInterpreterDelete, TfLiteInterpreter*)
    TFLB_FN(TfLiteTensor*, TfLiteInterpreterGetInputTensor, const TfLiteInterpreter*, int32_t)
    TFLB_FN(int32_t, TfLiteInterpreterGetInputTensorCount, const TfLiteInterpreter*)
    TFLB_FN(const TfLiteTensor*, TfLiteInterpreterGetOutputTensor, const TfLiteInterpreter*, int32_t)
    TFLB_FN(int32_t, TfLiteInterpreterGetOutputTensorCount, const TfLiteInterpreter*)
    TFLB_FN(int32_t, TfLiteInterpreterGetSignatureCount, const TfLiteInterpreter*)
    TFLB_FN(const char*, TfLiteInterpreterGetSignatureKey, const TfLiteInterpreter*, int32_t)
    TFLB_FN(TfLiteSignatureRunner*, TfLiteInterpreterGetSignatureRunner, const TfLiteInterpreter*, const char*)
    TFLB_FN(TfLiteStatus, TfLiteInterpreterInvoke, TfLiteInterpreter*)
    TFLB_FN(TfLiteInterpreterOptions*, TfLiteInterpreterOptionsCreate, void)
    TFLB_FN(void, TfLiteInterpreterOptionsDelete, TfLiteInterpreterOptions*)
    TFLB_FN(void, TfLiteInterpreterOptionsSetNumThreads, TfLiteInterpreterOptions*, int32_t)
    TFLB_FN(TfLiteStatus, TfLiteInterpreterResizeInputTensor, TfLiteInterpreter*, int32_t, const int*, int32_t)
    TFLB_FN(TfLiteModel*, TfLiteModelCreate, const void*, size_t)
    TFLB_FN(void, TfLiteModelDelete, TfLiteModel*)
    TFLB_FN(TfLiteStatus, TfLiteSignatureRunnerAllocateTensors, TfLiteSignatureRunner*)
    TFLB_FN(void, TfLiteSignatureRunnerDelete, TfLiteSignatureRunner*)
    TFLB_FN(size_t, TfLiteSignatureRunnerGetInputCount, const TfLiteSignatureRunner*)
    TFLB_FN(const char*, TfLiteSignatureRunnerGetInputName, const TfLiteSignatureRunner*, int32_t)
    TFLB_FN(TfLiteTensor*, TfLiteSignatureRunnerGetInputTensor, TfLiteSignatureRunner*, const char*)
    TFLB_FN(const char*, TfLiteSignatureRunnerGetOutputName, const TfLiteSignatureRunner*, int32_t)
    TFLB_FN(const TfLiteTensor*, TfLiteSignatureRunnerGetOutputTensor, const TfLiteSignatureRunner*, const char*)
    TFLB_FN(TfLiteStatus, TfLiteSignatureRunnerInvoke, TfLiteSignatureRunner*)
    TFLB_FN(TfLiteStatus, TfLiteSignatureRunnerResizeInputTensor, TfLiteSignatureRunner*, const char*, const int*,
            int32_t)
    TFLB_FN(size_t, TfLiteTensorByteSize, const TfLiteTensor*)
    TFLB_FN(TfLiteStatus, TfLiteTensorCopyFromBuffer, TfLiteTensor*, const void*, size_t)
    TFLB_FN(TfLiteStatus, TfLiteTensorCopyToBuffer, const TfLiteTensor*, void*, size_t)
    TFLB_FN(int32_t, TfLiteTensorDim, const TfLiteTensor*, int32_t)
    TFLB_FN(const char*, TfLiteTensorName, const TfLiteTensor*)
    TFLB_FN(int32_t, TfLiteTensorNumDims, const TfLiteTensor*)
#undef TFLB_FN
};

// Runtime loading of the native library (LoadLibrary on Windows, dlopen elsewhere).
class NativeLibrary {
public:
    bool open(const std::string& path, std::string& error) {
#ifdef POLLYTTS_TFLITE_STATIC
        if (path == kLinkedLibrary) {
            linked_ = true;
            return true;
        }
#endif
#ifdef _WIN32
        int n = MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, nullptr, 0);
        if (n <= 0) {
            error = "invalid library path";
            return false;
        }
        std::wstring wide(static_cast<size_t>(n), L'\0');
        MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, wide.data(), n);
        // Lets a dependency next to the DLL be found.
        handle_ = LoadLibraryExW(wide.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
        if (!handle_) {
            error = "cannot load " + path + " (Windows error " + std::to_string(GetLastError()) + ")";
            return false;
        }
#else
        handle_ = dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
        if (!handle_) {
            const char* e = dlerror();
            error = "cannot load " + path + ": " + (e ? e : "unknown error");
            return false;
        }
#endif
        return true;
    }

    void* symbol(const char* name) const {
#ifdef POLLYTTS_TFLITE_STATIC
        if (linked_) return polly_tflite_static_symbol(name);
#endif
#ifdef _WIN32
        return reinterpret_cast<void*>(GetProcAddress(handle_, name));
#else
        return dlsym(handle_, name);
#endif
    }

    ~NativeLibrary() {
        // The library stays loaded: TFLite worker threads may outlive the bridge at exit.
    }

private:
#ifdef POLLYTTS_TFLITE_STATIC
    bool linked_ = false;
#endif
#ifdef _WIN32
    HMODULE handle_ = nullptr;
#else
    void* handle_ = nullptr;
#endif
};

uint32_t kind_of(uint32_t handle) { return handle >> 24; }

bool returns_status(uint32_t n) {
    switch (n) {
    case TFLB_TfLiteInterpreterAllocateTensors:
    case TFLB_TfLiteInterpreterInvoke:
    case TFLB_TfLiteInterpreterResizeInputTensor:
    case TFLB_TfLiteSignatureRunnerAllocateTensors:
    case TFLB_TfLiteSignatureRunnerInvoke:
    case TFLB_TfLiteSignatureRunnerResizeInputTensor:
    case TFLB_TfLiteTensorCopyFromBuffer:
    case TFLB_TfLiteTensorCopyToBuffer:
        return true;
    default:
        return false;
    }
}

}  // namespace

struct Bridge::Impl {
    struct Object {
        uint32_t kind = 0;
        void* native = nullptr;
        uint32_t owner = 0;  // interpreter handle for runners and tensors
        bool orphaned = false;  // runner whose interpreter was deleted
        std::shared_ptr<std::vector<uint8_t>> model_bytes;  // models and interpreters
    };

    NativeLibrary lib;
    Api api;
    BridgeOptions options;
    std::mutex mutex;
    std::unordered_map<uint32_t, Object> objects;
    std::unordered_map<const void*, uint32_t> tensor_handles;
    uint32_t next_serial = 1;
    std::vector<uint8_t> scratch;

    // ---- handles --------------------------------------------------------------------
    uint32_t add(uint32_t kind, void* native, uint32_t owner = 0,
                 std::shared_ptr<std::vector<uint8_t>> bytes = nullptr) {
        if (!native || next_serial > kMaxSerial) return 0;
        uint32_t h = (kind << 24) | next_serial++;
        objects[h] = Object{kind, native, owner, false, std::move(bytes)};
        return h;
    }

    Object* find(uint32_t handle, uint32_t kind) {
        if (handle == 0 || kind_of(handle) != kind) return nullptr;
        auto it = objects.find(handle);
        if (it == objects.end() || it->second.orphaned) return nullptr;
        return &it->second;
    }

    template <class T>
    T* get(uint32_t handle, uint32_t kind) {
        Object* o = find(handle, kind);
        return o ? static_cast<T*>(o->native) : nullptr;
    }

    // Tensor pointers are stable for an interpreter's lifetime, so the same tensor always
    // gets the same handle.
    uint32_t tensor_handle(const TfLiteTensor* t, uint32_t interpreter) {
        if (!t) return 0;
        auto it = tensor_handles.find(t);
        if (it != tensor_handles.end()) return it->second;
        uint32_t h = add(TFLB_KIND_TENSOR, const_cast<TfLiteTensor*>(t), interpreter);
        if (h) tensor_handles[t] = h;
        return h;
    }

    void drop_interpreter_children(uint32_t interpreter) {
        for (auto it = objects.begin(); it != objects.end();) {
            Object& o = it->second;
            if (o.owner != interpreter) {
                ++it;
            } else if (o.kind == TFLB_KIND_TENSOR) {
                tensor_handles.erase(o.native);
                it = objects.erase(it);
            } else {
                o.orphaned = true;  // runner: only TfLiteSignatureRunnerDelete is still allowed
                ++it;
            }
        }
    }

    // ---- guest memory helpers -------------------------------------------------------
    static bool read_string(pemu::GuestMemory& mem, uint32_t addr, std::string& out) {
        if (addr == 0) return false;
        auto s = mem.read_cstr(addr, kMaxGuestString);
        if (!s) return false;
        out = std::move(*s);
        return true;
    }

    static bool read_dims(pemu::GuestMemory& mem, uint32_t addr, uint32_t count, std::vector<int>& dims) {
        if (static_cast<int32_t>(count) < 0 || static_cast<int32_t>(count) > kMaxDims) return false;
        dims.assign(count, 0);
        if (count == 0) return true;
        return mem.read(addr, dims.data(), count * sizeof(int));
    }

    // Writes a native string to the guest as described in tflite_calls.h.
    static uint32_t return_string(pemu::GuestMemory& mem, const char* s, uint32_t buf, uint32_t buf_size) {
        if (!s) return TFLB_NO_STRING;
        size_t len = std::strlen(s);
        if (len >= kMaxGuestString * 64) return TFLB_NO_STRING;
        if (buf != 0 && buf_size > len && !mem.write(buf, s, len + 1)) return TFLB_NO_STRING;
        return static_cast<uint32_t>(len);
    }

    // ---- calls ----------------------------------------------------------------------
    uint32_t model_create(const uint32_t a[7], pemu::GuestMemory& mem) {
        if (a[0] == 0 || a[1] == 0 || a[1] > kMaxModelBytes) return 0;
        // TFLite reads the model buffer for as long as the model or any interpreter made
        // from it lives, so the host keeps its own copy and shares it with them.
        auto bytes = std::make_shared<std::vector<uint8_t>>(a[1]);
        if (!mem.read(a[0], bytes->data(), bytes->size())) return 0;
        TfLiteModel* m = api.TfLiteModelCreate(bytes->data(), bytes->size());
        uint32_t h = add(TFLB_KIND_MODEL, m, 0, bytes);
        if (m && !h) api.TfLiteModelDelete(m);
        return h;
    }

    uint32_t interpreter_create(const uint32_t a[7]) {
        Object* model = find(a[0], TFLB_KIND_MODEL);
        if (!model) return 0;
        TfLiteInterpreterOptions* opts = nullptr;
        if (a[1] != 0) {
            opts = get<TfLiteInterpreterOptions>(a[1], TFLB_KIND_OPTIONS);
            if (!opts) return 0;
        }
        TfLiteInterpreter* in = api.TfLiteInterpreterCreate(static_cast<TfLiteModel*>(model->native), opts);
        uint32_t h = add(TFLB_KIND_INTERPRETER, in, 0, model->model_bytes);
        if (in && !h) api.TfLiteInterpreterDelete(in);
        return h;
    }

    uint32_t copy_from_buffer(const uint32_t a[7], pemu::GuestMemory& mem) {
        auto* t = get<TfLiteTensor>(a[0], TFLB_KIND_TENSOR);
        if (!t || a[2] > kMaxTensorBytes || (a[1] == 0 && a[2] != 0)) return kStatusError;
        if (a[2] != api.TfLiteTensorByteSize(t)) return kStatusError;
        scratch.resize(a[2]);
        if (a[2] != 0 && !mem.read(a[1], scratch.data(), a[2])) return kStatusError;
        return static_cast<uint32_t>(api.TfLiteTensorCopyFromBuffer(t, scratch.data(), a[2]));
    }

    uint32_t copy_to_buffer(const uint32_t a[7], pemu::GuestMemory& mem) {
        auto* t = get<TfLiteTensor>(a[0], TFLB_KIND_TENSOR);
        if (!t || a[2] > kMaxTensorBytes || (a[1] == 0 && a[2] != 0)) return kStatusError;
        if (a[2] != api.TfLiteTensorByteSize(t)) return kStatusError;
        scratch.resize(a[2]);
        TfLiteStatus s = api.TfLiteTensorCopyToBuffer(t, scratch.data(), a[2]);
        if (s != 0) return static_cast<uint32_t>(s);
        if (a[2] != 0 && !mem.write(a[1], scratch.data(), a[2])) return kStatusError;
        return 0;
    }

    uint32_t dispatch(uint32_t n, const uint32_t a[7], pemu::GuestMemory& mem) {
        const auto i0 = static_cast<int32_t>(a[1]);
        switch (n) {
        case TFLB_TfLiteModelCreate:
            return model_create(a, mem);
        case TFLB_TfLiteModelDelete: {
            Object* o = find(a[0], TFLB_KIND_MODEL);
            if (o) {
                api.TfLiteModelDelete(static_cast<TfLiteModel*>(o->native));
                objects.erase(a[0]);
            }
            return 0;
        }
        case TFLB_TfLiteInterpreterOptionsCreate:
            return add(TFLB_KIND_OPTIONS, api.TfLiteInterpreterOptionsCreate());
        case TFLB_TfLiteInterpreterOptionsDelete: {
            if (auto* o = get<TfLiteInterpreterOptions>(a[0], TFLB_KIND_OPTIONS)) {
                api.TfLiteInterpreterOptionsDelete(o);
                objects.erase(a[0]);
            }
            return 0;
        }
        case TFLB_TfLiteInterpreterOptionsSetNumThreads: {
            if (auto* o = get<TfLiteInterpreterOptions>(a[0], TFLB_KIND_OPTIONS)) {
                int32_t threads = options.num_threads_override > 0 ? options.num_threads_override : i0;
                if (options.trace) std::fprintf(stderr, "tflite: guest asked for %d threads, using %d\n", i0, threads);
                api.TfLiteInterpreterOptionsSetNumThreads(o, threads);
            }
            return 0;
        }
        case TFLB_TfLiteInterpreterCreate:
            return interpreter_create(a);
        case TFLB_TfLiteInterpreterDelete: {
            if (auto* in = get<TfLiteInterpreter>(a[0], TFLB_KIND_INTERPRETER)) {
                drop_interpreter_children(a[0]);
                api.TfLiteInterpreterDelete(in);
                objects.erase(a[0]);
            }
            return 0;
        }
        case TFLB_TfLiteInterpreterGetInputTensorCount: {
            auto* in = get<TfLiteInterpreter>(a[0], TFLB_KIND_INTERPRETER);
            return in ? static_cast<uint32_t>(api.TfLiteInterpreterGetInputTensorCount(in)) : 0;
        }
        case TFLB_TfLiteInterpreterGetOutputTensorCount: {
            auto* in = get<TfLiteInterpreter>(a[0], TFLB_KIND_INTERPRETER);
            return in ? static_cast<uint32_t>(api.TfLiteInterpreterGetOutputTensorCount(in)) : 0;
        }
        case TFLB_TfLiteInterpreterGetInputTensor: {
            auto* in = get<TfLiteInterpreter>(a[0], TFLB_KIND_INTERPRETER);
            if (!in || i0 < 0 || i0 >= api.TfLiteInterpreterGetInputTensorCount(in)) return 0;
            return tensor_handle(api.TfLiteInterpreterGetInputTensor(in, i0), a[0]);
        }
        case TFLB_TfLiteInterpreterGetOutputTensor: {
            auto* in = get<TfLiteInterpreter>(a[0], TFLB_KIND_INTERPRETER);
            if (!in || i0 < 0 || i0 >= api.TfLiteInterpreterGetOutputTensorCount(in)) return 0;
            return tensor_handle(api.TfLiteInterpreterGetOutputTensor(in, i0), a[0]);
        }
        case TFLB_TfLiteInterpreterResizeInputTensor: {
            auto* in = get<TfLiteInterpreter>(a[0], TFLB_KIND_INTERPRETER);
            std::vector<int> dims;
            if (!in || i0 < 0 || i0 >= api.TfLiteInterpreterGetInputTensorCount(in) ||
                !read_dims(mem, a[2], a[3], dims))
                return kStatusError;
            return static_cast<uint32_t>(api.TfLiteInterpreterResizeInputTensor(
                in, i0, dims.data(), static_cast<int32_t>(dims.size())));
        }
        case TFLB_TfLiteInterpreterAllocateTensors: {
            auto* in = get<TfLiteInterpreter>(a[0], TFLB_KIND_INTERPRETER);
            return in ? static_cast<uint32_t>(api.TfLiteInterpreterAllocateTensors(in)) : kStatusError;
        }
        case TFLB_TfLiteInterpreterInvoke: {
            auto* in = get<TfLiteInterpreter>(a[0], TFLB_KIND_INTERPRETER);
            return in ? static_cast<uint32_t>(api.TfLiteInterpreterInvoke(in)) : kStatusError;
        }
        case TFLB_TfLiteInterpreterGetSignatureCount: {
            auto* in = get<TfLiteInterpreter>(a[0], TFLB_KIND_INTERPRETER);
            return in ? static_cast<uint32_t>(api.TfLiteInterpreterGetSignatureCount(in)) : 0;
        }
        case TFLB_TfLiteInterpreterGetSignatureKey: {
            auto* in = get<TfLiteInterpreter>(a[0], TFLB_KIND_INTERPRETER);
            if (!in || i0 < 0 || i0 >= api.TfLiteInterpreterGetSignatureCount(in)) return TFLB_NO_STRING;
            return return_string(mem, api.TfLiteInterpreterGetSignatureKey(in, i0), a[2], a[3]);
        }
        case TFLB_TfLiteInterpreterGetSignatureRunner: {
            auto* in = get<TfLiteInterpreter>(a[0], TFLB_KIND_INTERPRETER);
            std::string key;
            if (!in || !read_string(mem, a[1], key)) return 0;
            TfLiteSignatureRunner* r = api.TfLiteInterpreterGetSignatureRunner(in, key.c_str());
            uint32_t h = add(TFLB_KIND_RUNNER, r, a[0]);
            if (r && !h) api.TfLiteSignatureRunnerDelete(r);
            return h;
        }
        case TFLB_TfLiteSignatureRunnerDelete: {
            // Allowed on an orphaned runner: it only frees the C wrapper.
            auto it = objects.find(a[0]);
            if (a[0] != 0 && kind_of(a[0]) == TFLB_KIND_RUNNER && it != objects.end()) {
                api.TfLiteSignatureRunnerDelete(static_cast<TfLiteSignatureRunner*>(it->second.native));
                objects.erase(it);
            }
            return 0;
        }
        case TFLB_TfLiteSignatureRunnerGetInputCount: {
            auto* r = get<TfLiteSignatureRunner>(a[0], TFLB_KIND_RUNNER);
            return r ? static_cast<uint32_t>(api.TfLiteSignatureRunnerGetInputCount(r)) : 0;
        }
        case TFLB_TfLiteSignatureRunnerGetInputName:
        case TFLB_TfLiteSignatureRunnerGetOutputName: {
            auto* r = get<TfLiteSignatureRunner>(a[0], TFLB_KIND_RUNNER);
            if (!r || i0 < 0) return TFLB_NO_STRING;
            // TFLite 2.10 does not range-check the index, so the bridge does for inputs;
            // there is no output count in the guest's import list, so outputs are checked
            // by TFLite builds that have TfLiteSignatureRunnerGetOutputCount only.
            if (n == TFLB_TfLiteSignatureRunnerGetInputName) {
                if (static_cast<size_t>(i0) >= api.TfLiteSignatureRunnerGetInputCount(r)) return TFLB_NO_STRING;
                return return_string(mem, api.TfLiteSignatureRunnerGetInputName(r, i0), a[2], a[3]);
            }
            if (output_count && static_cast<size_t>(i0) >= output_count(r)) return TFLB_NO_STRING;
            return return_string(mem, api.TfLiteSignatureRunnerGetOutputName(r, i0), a[2], a[3]);
        }
        case TFLB_TfLiteSignatureRunnerGetInputTensor:
        case TFLB_TfLiteSignatureRunnerGetOutputTensor: {
            Object* o = find(a[0], TFLB_KIND_RUNNER);
            std::string name;
            if (!o || !read_string(mem, a[1], name)) return 0;
            auto* r = static_cast<TfLiteSignatureRunner*>(o->native);
            const TfLiteTensor* t = n == TFLB_TfLiteSignatureRunnerGetInputTensor
                                        ? api.TfLiteSignatureRunnerGetInputTensor(r, name.c_str())
                                        : api.TfLiteSignatureRunnerGetOutputTensor(r, name.c_str());
            return tensor_handle(t, o->owner);
        }
        case TFLB_TfLiteSignatureRunnerResizeInputTensor: {
            auto* r = get<TfLiteSignatureRunner>(a[0], TFLB_KIND_RUNNER);
            std::string name;
            std::vector<int> dims;
            if (!r || !read_string(mem, a[1], name) || !read_dims(mem, a[2], a[3], dims)) return kStatusError;
            return static_cast<uint32_t>(api.TfLiteSignatureRunnerResizeInputTensor(
                r, name.c_str(), dims.data(), static_cast<int32_t>(dims.size())));
        }
        case TFLB_TfLiteSignatureRunnerAllocateTensors: {
            auto* r = get<TfLiteSignatureRunner>(a[0], TFLB_KIND_RUNNER);
            return r ? static_cast<uint32_t>(api.TfLiteSignatureRunnerAllocateTensors(r)) : kStatusError;
        }
        case TFLB_TfLiteSignatureRunnerInvoke: {
            auto* r = get<TfLiteSignatureRunner>(a[0], TFLB_KIND_RUNNER);
            return r ? static_cast<uint32_t>(api.TfLiteSignatureRunnerInvoke(r)) : kStatusError;
        }
        case TFLB_TfLiteTensorNumDims: {
            auto* t = get<TfLiteTensor>(a[0], TFLB_KIND_TENSOR);
            return t ? static_cast<uint32_t>(api.TfLiteTensorNumDims(t)) : 0;
        }
        case TFLB_TfLiteTensorDim: {
            auto* t = get<TfLiteTensor>(a[0], TFLB_KIND_TENSOR);
            if (!t || i0 < 0 || i0 >= api.TfLiteTensorNumDims(t)) return 0;
            return static_cast<uint32_t>(api.TfLiteTensorDim(t, i0));
        }
        case TFLB_TfLiteTensorByteSize: {
            auto* t = get<TfLiteTensor>(a[0], TFLB_KIND_TENSOR);
            if (!t) return 0;
            size_t size = api.TfLiteTensorByteSize(t);
            return size > 0xffffffffu ? 0 : static_cast<uint32_t>(size);
        }
        case TFLB_TfLiteTensorName: {
            auto* t = get<TfLiteTensor>(a[0], TFLB_KIND_TENSOR);
            return t ? return_string(mem, api.TfLiteTensorName(t), a[2], a[3]) : TFLB_NO_STRING;
        }
        case TFLB_TfLiteTensorCopyFromBuffer:
            return copy_from_buffer(a, mem);
        case TFLB_TfLiteTensorCopyToBuffer:
            return copy_to_buffer(a, mem);
        default:
            return 0xffffffdau;  // -ENOSYS
        }
    }

    // Optional (TFLite 2.10 exports it, but the guest does not import it).
    size_t (*output_count)(const TfLiteSignatureRunner*) = nullptr;
};

Bridge::Bridge(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}

Bridge::~Bridge() = default;

std::unique_ptr<Bridge> Bridge::load(const std::string& library_path, BridgeOptions options, std::string& error) {
    auto impl = std::make_unique<Impl>();
    if (!impl->lib.open(library_path, error)) return nullptr;

    Api& api = impl->api;
#define TFLB_RESOLVE(n, name)                                                     \
    api.name = reinterpret_cast<decltype(api.name)>(impl->lib.symbol(#name));     \
    if (!api.name) {                                                              \
        error = library_path + " has no " #name;                                  \
        return nullptr;                                                           \
    }
    TFLB_CALL_LIST(TFLB_RESOLVE)
#undef TFLB_RESOLVE
    impl->output_count = reinterpret_cast<size_t (*)(const TfLiteSignatureRunner*)>(
        impl->lib.symbol("TfLiteSignatureRunnerGetOutputCount"));

    if (options.num_threads_override <= 0) {
        if (const char* env = std::getenv("POLLYTTS_TFLITE_THREADS")) {
            char* end = nullptr;
            long v = std::strtol(env, &end, 10);
            if (end != env && *end == '\0' && v > 0 && v <= 256) {
                options.num_threads_override = static_cast<int>(v);
            } else {
                error = "POLLYTTS_TFLITE_THREADS must be a whole number from 1 to 256";
                return nullptr;
            }
        }
    }
    if (const char* env = std::getenv("POLLYTTS_TFLITE_TRACE"); env && std::strcmp(env, "1") == 0) {
        options.trace = true;
    }
    impl->options = options;
    return std::unique_ptr<Bridge>(new Bridge(std::move(impl)));
}

uint32_t Bridge::call(uint32_t number, const uint32_t args[7], pemu::GuestMemory& mem) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    uint32_t n = number - TFLB_CALL_BASE;
    uint32_t r = 0xffffffdau;  // -ENOSYS
    const auto start = std::chrono::steady_clock::now();
    if (n < TFLB_CALL_COUNT) {
        try {
            r = impl_->dispatch(n, args, mem);
        } catch (const std::exception& e) {  // std::bad_alloc from a guest-sized buffer
            std::fprintf(stderr, "tflite: call %u failed: %s\n", n, e.what());
            r = returns_status(n) ? kStatusError : 0;
        }
    }
    if (impl_->options.trace) {
        const auto us = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start);
        std::fprintf(stderr, "tflite: call %u (%08x, %08x, %08x, %08x) -> %08x in %lld us\n", n, args[0], args[1],
                     args[2], args[3], r, static_cast<long long>(us.count()));
    }
    return r;
}

}  // namespace tflb
