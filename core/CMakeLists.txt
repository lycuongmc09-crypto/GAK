cmake_minimum_required(VERSION 3.22)
project(fg_engine C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

option(FG_BUILD_OFFLINE_BENCH "Build desktop offline interpolation benchmark" OFF)
option(FG_BUILD_TESTS "Build C ABI contract tests" OFF)

# --- locate glslc ---------------------------------------------------------
set(_glslc_hints "")
if(DEFINED CMAKE_ANDROID_NDK)
  list(APPEND _glslc_hints
    "${CMAKE_ANDROID_NDK}/toolchains/llvm/prebuilt/windows-x86_64/bin"
    "${CMAKE_ANDROID_NDK}/toolchains/llvm/prebuilt/linux-x86_64/bin"
    "${CMAKE_ANDROID_NDK}/toolchains/llvm/prebuilt/darwin-x86_64/bin"
    "${CMAKE_ANDROID_NDK}/shader-tools/windows-x86_64"
    "${CMAKE_ANDROID_NDK}/shader-tools/linux-x86_64"
    "${CMAKE_ANDROID_NDK}/shader-tools/darwin-x86_64")
endif()
find_program(FG_GLSLC NAMES glslc glslc.exe HINTS ${_glslc_hints})
if(NOT FG_GLSLC)
  message(FATAL_ERROR "glslc not found. Pass -DFG_GLSLC=/path/to/glslc")
endif()
message(STATUS "fg_engine: glslc = ${FG_GLSLC}")

# --- embedded shaders -----------------------------------------------------
set(FG_SHADER_SOURCES
  copy.comp
  luma.comp
  flow.comp
  warp.comp
  present.vert
  present.frag
)

set(FG_SHADER_HEADERS "")
set(FG_SHADER_OUT_DIR "${CMAKE_CURRENT_BINARY_DIR}/generated")
file(MAKE_DIRECTORY "${FG_SHADER_OUT_DIR}")

foreach(_sh IN LISTS FG_SHADER_SOURCES)
  string(MAKE_C_IDENTIFIER "${_sh}" _id)
  set(_spv "${FG_SHADER_OUT_DIR}/fg_shader_${_id}.spv")
  set(_out "${FG_SHADER_OUT_DIR}/fg_shader_${_id}.h")
  add_custom_command(
    OUTPUT "${_out}"
    COMMAND "${FG_GLSLC}" -O --target-env=vulkan1.1 -mfmt=bin -o "${_spv}"
            "${CMAKE_CURRENT_SOURCE_DIR}/shaders/${_sh}"
    COMMAND "${CMAKE_COMMAND}" "-DIN=${_spv}" "-DOUT=${_out}"
            "-DSYM=fg_shader_${_id}" -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/embed_spirv.cmake"
    DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/shaders/${_sh}"
            "${CMAKE_CURRENT_SOURCE_DIR}/cmake/embed_spirv.cmake"
    COMMENT "glslc ${_sh}"
    VERBATIM)
  list(APPEND FG_SHADER_HEADERS "${_out}")
endforeach()

add_custom_target(fg_shaders ALL DEPENDS ${FG_SHADER_HEADERS})

# --- engine library -------------------------------------------------------
add_library(fg_engine STATIC src/fg_engine.cpp)
add_dependencies(fg_engine fg_shaders)
target_compile_features(fg_engine PUBLIC cxx_std_17)
target_include_directories(fg_engine
  PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include"
  PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src" "${FG_SHADER_OUT_DIR}")
target_compile_options(fg_engine PRIVATE
  $<$<COMPILE_LANGUAGE:CXX>:-Wall -Wextra -Wno-unused-parameter>)

if(ANDROID)
  target_link_libraries(fg_engine PUBLIC vulkan android log)
else()
  find_package(Vulkan REQUIRED)
  target_link_libraries(fg_engine PUBLIC Vulkan::Vulkan)
endif()

if(FG_BUILD_OFFLINE_BENCH)
  add_subdirectory(tools/offline_bench)
endif()
if(FG_BUILD_TESTS)
  enable_testing()
  add_executable(fg_contract_test tests/fg_contract_test.cpp)
  target_link_libraries(fg_contract_test PRIVATE fg_engine)
  add_test(NAME fg_contract_test COMMAND fg_contract_test)
endif()
