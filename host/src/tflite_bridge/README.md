# Native TensorFlow Lite bridge

The neural engine (`bundle/madeleine_ntts/engine/libtts_engine.so`, 32-bit ARM) links
`libtensorflowlite_c.so` and calls 32 functions of the TensorFlow Lite C API. Under the
emulator those functions normally run as emulated ARM code. With the bridge, a small ARM
stub library takes the place of `libtensorflowlite_c.so` and forwards each call to the host,
which runs it on a native x64 `tensorflowlite_c.dll`.

Parts:

- `bundle/common/tflite_stub/tflite_calls.h`: call numbers and calling convention, shared
  by both sides.
- `bundle/common/tflite_stub/tflite_stub.c`, `tflite_stub.map`, `build_stub.sh`: the guest
  stub. It exports the 32 functions under symbol version `VERS_1.0`, like the original
  TFLite 2.10.0 library. Each function does `svc #0` with `r7 = 0x5000 + call number`.
- `host/src/tflite_bridge/bridge.h`, `bridge.cpp`: the host side. It loads the native
  library at run time (`LoadLibraryExW` on Windows, `dlopen` elsewhere), hands the guest
  opaque 32-bit handles, and copies data between guest memory and TFLite.
- `bundle/common/tflite_stub/bridge_selftest.c`: an ARM program that passes invalid
  handles, pointers and sizes and checks that each call fails cleanly.

## Using it

```
polly_run --tflite D:\pollytts\host\third_party\tflite_build\tensorflowlite_c.dll ^
  --mount /opt/tfl=D:\pollytts\bundle\common\tflite_stub ^
  --mount /opt/m=D:\pollytts\bundle\madeleine_ntts ^
  --mount /lib=D:\pollytts\bundle\madeleine_ntts\engine\sysroot_lib ^
  --env LD_LIBRARY_PATH=/opt/tfl:/opt/m/engine:/opt/m/ivonatts ^
  -- /opt/m/tools/tts_synth /opt/m/engine/libtts_engine.so /opt/m/ivonatts --server
```

The stub folder must come first in `LD_LIBRARY_PATH` so the dynamic linker picks the stub
instead of the original ARM library. If the stub is loaded but `--tflite` is not given, the
stub prints one line saying so and every TFLite call fails (the engine then produces no
neural audio).

Environment variables read by the bridge:

- `POLLYTTS_TFLITE_THREADS=N` (1 to 256): use N threads instead of the number the engine
  asks for. The engine asks for 1. With the current model this makes no measurable
  difference, because TFLite inference is a small part of the total time.
- `POLLYTTS_TFLITE_TRACE=1`: print every call, its arguments, result and duration to stderr.

Known requirement in the emulator: `Process::dispatch` must send only the bridge's numbers
(0x5000 to 0x5fff) to the host call handler. If it sends every number from 0x5000 up, the
ARM private system calls `cacheflush` (0xf0002) and `set_tls` (0xf0005) also go to the
bridge, and the guest fails at start with "cannot set up thread-local storage".

## What the bridge checks

Every handle carries its object kind in the high byte, so a handle of the wrong kind or an
unknown or deleted handle is rejected. Guest pointers are read and written only through
`GuestMemory::read`, `write` and `read_cstr`, so an unmapped pointer gives an error result.
Model size is limited to 512 MB, tensor copies to 512 MB and must match the tensor's byte
size, dimension lists to 16 entries, and guest strings to 1024 bytes. Errors return NULL
handles, `kTfLiteError` (1) for status results, and 0 for counts.

The host keeps its own copy of each model's bytes for as long as the model or any
interpreter made from it exists, as TensorFlow Lite requires. Deleting an interpreter
removes its tensor handles; signature runners made from it can then only be deleted.

Strings returned to the guest (tensor names, signature keys, input and output names) are
copied once into memory the stub allocates and never frees, keyed by handle and index, so
the pointer stays valid like TFLite's own. This costs a few bytes per name for each voice
load.

## Building the native TensorFlow Lite library

Version: TensorFlow v2.10.1 (commit fdfc646704c37bdf450525f6ced9d80df86e4993), the same
2.10 line as the engine's own library (2.10.0). Built with the Visual Studio 2022 Build
Tools (MSVC 19.44), CMake and Ninja, Release, x64, with the XNNPACK delegate on (TFLite's
default), GPU and NNAPI off.

```
git -c core.longpaths=true clone --depth 1 --branch v2.10.1 ^
    https://github.com/tensorflow/tensorflow.git host\third_party\tensorflow_src
host\src\tflite_bridge\build_tflite.bat
```

`build_tflite.bat` applies `tflite_v2.10.1_windows.patch` to the source once, configures
`tensorflow/lite/c` into `host\third_party\tflite_build`, and builds the
`tensorflowlite_c` target. CMake downloads the TFLite dependencies (Abseil, Eigen,
FlatBuffers, ruy, XNNPACK, cpuinfo, pthreadpool, farmhash, fft2d, gemmlowp) at the versions
pinned by the v2.10.1 sources (977 build steps; the build time was not measured).
The result is `host\third_party\tflite_build\tensorflowlite_c.dll`; it depends only on
Windows system DLLs and the MSVC runtime (MSVCP140, VCRUNTIME140, VCRUNTIME140_1), which must be
present or shipped next to it. It is about 3 MB.

The patch fixes three problems in the v2.10.1 CMake files on Windows:

- `tensorflow/lite/c/CMakeLists.txt` lists `common.c`, which was renamed `common.cc`.
- `fft2d` links the Unix math library `m`, which does not exist with MSVC.
- `tensorflow-lite` publishes `TFL_STATIC_LIBRARY_BUILD` to everything that links it, which
  removes the `__declspec(dllexport)` markers from `tensorflowlite_c.dll`, so the DLL
  exported no TFLite functions. The patch makes that definition private.

## Android

The host code has no Windows-only parts outside the library loader, which uses `dlopen`
on other systems. On Android arm64 the library would come from the official TFLite AAR
(check which of its .so files exports the C API); the bridge needs only that the 32
functions are exported under their C names. This has not been built or tested on Android.
