cmake_minimum_required(VERSION 3.22)
project(fg_android LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Keep the engine sub-build from dragging desktop/CLI targets into the APK.
set(FG_BUILD_ANDROID_JNI OFF CACHE BOOL "" FORCE)
set(FG_BUILD_OFFLINE_BENCH OFF CACHE BOOL "" FORCE)
set(FG_BUILD_TESTS OFF CACHE BOOL "" FORCE)

# cpp -> main -> src -> app -> android -> repo root, then core/
add_subdirectory(
  "${CMAKE_CURRENT_SOURCE_DIR}/../../../../../core"
  "${CMAKE_CURRENT_BINARY_DIR}/core_build"
)

add_library(fg_android SHARED jni_bridge.cpp)

target_compile_options(fg_android PRIVATE -O2 -Wall)

target_link_libraries(fg_android PRIVATE
  fg_engine
  android
  log
  vulkan
  jnigraphics
)
