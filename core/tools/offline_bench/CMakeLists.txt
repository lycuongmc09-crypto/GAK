# Offline benchmark CLI for FgEngine (desktop / headless Vulkan).
# Included by core/CMakeLists.txt when FG_BUILD_OFFLINE_BENCH=ON.

find_package(Threads REQUIRED)

add_executable(offline_bench main.cpp)

set_target_properties(offline_bench PROPERTIES
    CXX_STANDARD 20
    CXX_STANDARD_REQUIRED ON
    CXX_EXTENSIONS OFF
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}"
    RUNTIME_OUTPUT_DIRECTORY_DEBUG "${CMAKE_BINARY_DIR}"
    RUNTIME_OUTPUT_DIRECTORY_RELEASE "${CMAKE_BINARY_DIR}"
    RUNTIME_OUTPUT_DIRECTORY_RELWITHDEBINFO "${CMAKE_BINARY_DIR}"
    RUNTIME_OUTPUT_DIRECTORY_MINSIZEREL "${CMAKE_BINARY_DIR}"
)

# fg_engine already exports core/include as PUBLIC; repeating it here keeps the
# target buildable even if it is configured standalone.
target_include_directories(offline_bench PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/../../include")

target_link_libraries(offline_bench PRIVATE fg_engine Threads::Threads)

if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(offline_bench PRIVATE -Wall -Wextra)
elseif(MSVC)
    target_compile_options(offline_bench PRIVATE /W3)
endif()
