@echo off
rem Builds the native Windows x64 tensorflowlite_c.dll from TensorFlow source (tag v2.10.1)
rem into host\third_party\tflite_build. See README.md in this folder.
rem The source checkout is expected in host\third_party\tensorflow_src:
rem   git -c core.longpaths=true clone --depth 1 --branch v2.10.1 https://github.com/tensorflow/tensorflow.git host\third_party\tensorflow_src
rem tflite_v2.10.1_windows.patch (in this folder) is applied to it once.
setlocal
set VSROOT=C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools
call "%VSROOT%\VC\Auxiliary\Build\vcvarsall.bat" x64 >nul || exit /b 1
set PATH=%VSROOT%\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin;%VSROOT%\Common7\IDE\CommonExtensions\Microsoft\CMake\Ninja;%PATH%
set SRC=%~dp0..\..\third_party\tensorflow_src
set OUT=%~dp0..\..\third_party\tflite_build
set PATCH=%~dp0tflite_v2.10.1_windows.patch
if not exist "%SRC%\tensorflow\lite\c\CMakeLists.txt" (
    echo TensorFlow source not found in %SRC%
    exit /b 1
)
git -C "%SRC%" apply --reverse --check "%PATCH%" >nul 2>&1
if errorlevel 1 (
    git -C "%SRC%" apply "%PATCH%" || exit /b 1
)
if not exist "%OUT%\build.ninja" (
    cmake -S "%SRC%\tensorflow\lite\c" -B "%OUT%" -G Ninja -DCMAKE_BUILD_TYPE=Release ^
        -DTFLITE_ENABLE_XNNPACK=ON -DTFLITE_ENABLE_GPU=OFF -DTFLITE_ENABLE_NNAPI=OFF ^
        -DCMAKE_POLICY_DEFAULT_CMP0077=NEW || exit /b 1
)
cmake --build "%OUT%" --target tensorflowlite_c %* || exit /b 1
echo Built %OUT%\tensorflowlite_c.dll
