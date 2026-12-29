cmake_minimum_required(VERSION 3.22)
project(Wyvern LANGUAGES C CXX ASM)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT ANDROID OR NOT ANDROID_ABI STREQUAL "arm64-v8a")
  message(FATAL_ERROR "Build with the Android NDK toolchain (arm64-v8a). Use scripts/build.sh.")
endif()

# Keep libWyvern.so compact (gc-sections + hidden visibility + optional ThinLTO).
add_compile_options(-ffunction-sections -fdata-sections -fvisibility=hidden)

set(PL_SDK "${CMAKE_CURRENT_SOURCE_DIR}/vendor/preloader-android" CACHE PATH "Path to preloader-android SDK")
if(NOT EXISTS "${PL_SDK}/CMakeLists.txt")
  # The preloader SDK has no licence of its own, so it is fetched from upstream, not vendored.
  include(FetchContent)
  FetchContent_Declare(preloader_android
    GIT_REPOSITORY https://github.com/LiteLDev/preloader-android.git
    GIT_TAG 5d108da350ce3e7f13f51415f81e65344ecd5d14)
  FetchContent_Populate(preloader_android)
  set(PL_SDK "${preloader_android_SOURCE_DIR}")
endif()
add_subdirectory("${PL_SDK}" "${CMAKE_BINARY_DIR}/_preloader")

add_subdirectory(src/boost)
add_subdirectory(src/vk)

add_library(Wyvern SHARED
  src/main.cpp
  src/menu.cpp
  src/safemode.cpp
  src/opt/game_opt.cpp
  src/turbo/gl.cpp
  src/turbo/world.cpp
  src/turbo/hooks.cpp
  src/turbo/viewport.S
  src/loader/diagnostics.cpp
  src/loader/fps_overlay.cpp
  src/loader/metrics.cpp
  src/loader/config.cpp
  src/loader/material_loader.cpp
  src/loader/resolve.cpp
  src/loader/log.cpp
  src/proxy/proxy.cpp
  src/proxy/thunks.S
  src/adapter/frame_walker.cpp
  src/adapter/vk_adapter.cpp
)
target_include_directories(Wyvern PRIVATE src)
target_link_libraries(Wyvern PRIVATE preloader wyvern_boost wyvern_vk GLESv3 EGL android log dl m)
target_compile_options(Wyvern PRIVATE -Os -fvisibility=hidden -fvisibility-inlines-hidden -Wall -Wextra)
# Bind runtime references from every object and archive locally before lld sees libpreloader.
target_link_options(Wyvern PRIVATE -Wl,--whole-archive -lc++_static -lc++abi -Wl,--no-whole-archive)
set(wyvern_exports "${CMAKE_CURRENT_SOURCE_DIR}/src/exports.map")
target_link_options(Wyvern PRIVATE "-Wl,--version-script=${wyvern_exports}")
set_property(TARGET Wyvern APPEND PROPERTY LINK_DEPENDS "${wyvern_exports}")
# 16 KB pages are required on newer Android devices; strip + gc-sections keeps levipack compact.
target_link_options(Wyvern PRIVATE -Wl,--gc-sections -Wl,-z,max-page-size=16384 -Wl,--exclude-libs,ALL -s)

add_custom_command(OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/turbo_shaders.hpp"
  COMMAND python3 "${CMAKE_CURRENT_SOURCE_DIR}/scripts/embed_shaders.py" "${CMAKE_CURRENT_BINARY_DIR}/turbo_shaders.hpp"
  DEPENDS third_party/asr/ffxm_fsr2_sample.h third_party/asr/ffxm_fsr2_upsample.h
          scripts/embed_shaders.py third_party/sgsr/sgsr1_shader_mobile.frag third_party/asr/spatial.frag)
target_sources(Wyvern PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/turbo_shaders.hpp")
target_include_directories(Wyvern PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
