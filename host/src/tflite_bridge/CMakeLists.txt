# Native TensorFlow Lite bridge. The native library is loaded at run time
# (polly_run --tflite <path>), so no TensorFlow headers or import libraries are needed here.
add_library(tflite_bridge STATIC bridge.cpp bridge.h)
target_include_directories(tflite_bridge
    PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../../../bundle/common/tflite_stub)
target_link_libraries(tflite_bridge PUBLIC pollyemu_core)
if(MSVC)
    target_compile_options(tflite_bridge PRIVATE /W4 /permissive- /utf-8 /external:W0)
    target_compile_definitions(tflite_bridge PRIVATE _CRT_SECURE_NO_WARNINGS NOMINMAX)
else()
    target_compile_options(tflite_bridge PRIVATE -Wall -Wextra)
    target_link_libraries(tflite_bridge PRIVATE ${CMAKE_DL_LIBS})
endif()

target_link_libraries(polly_run PRIVATE tflite_bridge)
target_compile_definitions(polly_run PRIVATE POLLYTTS_HAVE_TFLITE_BRIDGE=1)
