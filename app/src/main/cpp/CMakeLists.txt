cmake_minimum_required(VERSION 3.22.1)
project(loko2k_engine LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Enforce ARM64 target for iOS emulation engine
if(NOT ANDROID_ABI STREQUAL "arm64-v8a")
    message(WARNING "LOKO2K ARM64 engine targets arm64-v8a; current ABI is ${ANDROID_ABI}")
endif()

add_library(loko2k_engine SHARED
    src/macho_loader.cpp
    src/arm64_engine.cpp
    src/ios_runtime.cpp
    src/objc_hle_shims.cpp
    src/metallib_parser.cpp
    src/air_spirv_compiler.cpp
    src/metal_vulkan_backend.cpp
    src/audio_engine.cpp
    src/emulator_bridge_jni.cpp
)

target_include_directories(loko2k_engine PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)

target_compile_options(loko2k_engine PRIVATE
    -Wall
    -Wextra
    -Werror=return-type
    -O2
)

find_library(LOG_LIB log REQUIRED)
find_library(ANDROID_LIB android REQUIRED)
find_library(VULKAN_LIB vulkan)
find_library(AAUDIO_LIB aaudio)
find_library(ZLIB_LIB z)

target_link_libraries(loko2k_engine PRIVATE
    ${LOG_LIB}
    ${ANDROID_LIB}
)

if(VULKAN_LIB)
    target_compile_definitions(loko2k_engine PRIVATE LOKO2K_HAS_VULKAN=1)
    target_link_libraries(loko2k_engine PRIVATE ${VULKAN_LIB})
endif()

if(AAUDIO_LIB)
    target_compile_definitions(loko2k_engine PRIVATE LOKO2K_HAS_AAUDIO=1)
    target_link_libraries(loko2k_engine PRIVATE ${AAUDIO_LIB})
endif()

if(ZLIB_LIB)
    target_compile_definitions(loko2k_engine PRIVATE LOKO2K_HAS_ZLIB=1)
    target_link_libraries(loko2k_engine PRIVATE ${ZLIB_LIB})
endif()
