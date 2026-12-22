cmake_minimum_required(VERSION 3.22)
project(wyvern_vk LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

# Pinned upstream bgfx subset (commit eaab1be0799c8e24f1037c23c0a7f52daa2d5e31).
set(WYVERN_VENDOR_BGFX_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../../vendor/bgfx")

# glslang 15.1.0 (either local fetched copy in .build/glslang-15.1.0, vendor/glslang, or FetchContent).
set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
set(BUILD_EXTERNAL OFF CACHE BOOL "" FORCE)
set(ENABLE_GLSLANG_BINARIES OFF CACHE BOOL "" FORCE)
set(ENABLE_HLSL OFF CACHE BOOL "" FORCE)
set(ENABLE_OPT OFF CACHE BOOL "" FORCE)
set(ENABLE_SPVREMAPPER OFF CACHE BOOL "" FORCE)
set(GLSLANG_TESTS OFF CACHE BOOL "" FORCE)
set(GLSLANG_ENABLE_INSTALL OFF CACHE BOOL "" FORCE)

if(DEFINED WYVERN_GLSLANG_DIR AND EXISTS "${WYVERN_GLSLANG_DIR}/CMakeLists.txt")
  add_subdirectory("${WYVERN_GLSLANG_DIR}" "${CMAKE_CURRENT_BINARY_DIR}/glslang-build" EXCLUDE_FROM_ALL)
elseif(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../../vendor/glslang/CMakeLists.txt")
  add_subdirectory("${CMAKE_CURRENT_SOURCE_DIR}/../../vendor/glslang" "${CMAKE_CURRENT_BINARY_DIR}/glslang-build" EXCLUDE_FROM_ALL)
elseif(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/.build/glslang-15.1.0/CMakeLists.txt")
  add_subdirectory("${CMAKE_CURRENT_SOURCE_DIR}/.build/glslang-15.1.0" "${CMAKE_CURRENT_BINARY_DIR}/glslang-build" EXCLUDE_FROM_ALL)
else()
  include(FetchContent)
  FetchContent_Declare(
    glslang
    URL https://codeload.github.com/KhronosGroup/glslang/tar.gz/refs/tags/15.1.0
    URL_HASH SHA256=4bdcd8cdb330313f0d4deed7be527b0ac1c115ff272e492853a6e98add61b4bc
  )
  FetchContent_MakeAvailable(glslang)
endif()

# Pure M3 shader pipeline library (works identically on host Linux and Android arm64).
add_library(wyvern_vk_shader STATIC
  shader_blob.cpp
  shader_cache.cpp
  shader_compiler.cpp
)
target_include_directories(wyvern_vk_shader
  PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}"
    "${WYVERN_VENDOR_BGFX_DIR}/include"
)
target_link_libraries(wyvern_vk_shader
  PUBLIC
    glslang
    SPIRV
    glslang-default-resource-limits
)

if(ANDROID)
  # Full standalone Vulkan 1.1 RendererContextI backend static library.
  add_library(wyvern_vk STATIC
    wyvern_vk_backend.cpp
  )
  target_include_directories(wyvern_vk
    PUBLIC
      "${CMAKE_CURRENT_SOURCE_DIR}"
      "${WYVERN_VENDOR_BGFX_DIR}/include"
  )
  target_link_libraries(wyvern_vk
    PUBLIC
      wyvern_vk_shader
      android
      log
      dl
  )

  # Android arm64 headless self-test executable (run via adb shell on target phone).
  add_executable(wyvern_vk_selftest EXCLUDE_FROM_ALL
    selftest/wyvern_vk_selftest.cpp
  )
  target_link_libraries(wyvern_vk_selftest
    PRIVATE
      wyvern_vk
  )
  # 16 KB ELF alignment for Android 15+ devices.
  target_link_options(wyvern_vk_selftest PRIVATE -Wl,-z,max-page-size=16384)
else()
  # Host-side unit test suite (shader blob parser, GLSL ES 310 -> SPIR-V, disk cache, Vulkan 1.1 device policy).
  enable_testing()
  add_executable(wyvern_vk_host_test
    tests/host_test.cpp
  )
  target_link_libraries(wyvern_vk_host_test
    PRIVATE
      wyvern_vk_shader
  )
  add_test(NAME wyvern_vk_host_test COMMAND wyvern_vk_host_test)
  add_executable(wyvern_shader_corpus tests/corpus_test.cpp)
  target_link_libraries(wyvern_shader_corpus PRIVATE wyvern_vk_shader)
  if(DEFINED WYVERN_VULKAN_HEADERS)
    target_include_directories(wyvern_shader_corpus PRIVATE "${WYVERN_VULKAN_HEADERS}")
    target_compile_definitions(wyvern_shader_corpus PRIVATE WYVERN_CHECK_DESCRIPTORS)
  endif()
  if(WYVERN_SHADER_CORPUS)
    add_test(NAME wyvern_shader_corpus COMMAND wyvern_shader_corpus "${WYVERN_SHADER_CORPUS}")
  endif()
endif()

# Exercise actual command recording on a host ICD (e.g. Mesa lavapipe).
if(NOT ANDROID AND DEFINED WYVERN_VULKAN_HEADERS)
  add_library(wyvern_host_backend STATIC wyvern_vk_backend.cpp)
  target_include_directories(wyvern_host_backend PUBLIC "${WYVERN_VULKAN_HEADERS}")
  target_link_libraries(wyvern_host_backend PUBLIC wyvern_vk_shader dl)
  add_executable(wyvern_headless_test selftest/wyvern_vk_selftest.cpp)
  target_link_libraries(wyvern_headless_test PRIVATE wyvern_host_backend)
  add_test(NAME wyvern_headless_test COMMAND wyvern_headless_test --cache-dir "${CMAKE_CURRENT_BINARY_DIR}/selftest-cache")
  add_executable(wyvern_draw_test tests/draw_test.cpp)
  target_link_libraries(wyvern_draw_test PRIVATE wyvern_host_backend)
  add_test(NAME wyvern_draw_test COMMAND wyvern_draw_test)

  add_executable(wyvern_present_test tests/present_test.cpp
    ../adapter/vk_adapter.cpp ../adapter/frame_walker.cpp
    ../loader/metrics.cpp ../loader/log.cpp ../loader/fps_overlay.cpp
    ../loader/diagnostics.cpp ../loader/config.cpp ../boost/boost_config.cpp)
  target_include_directories(wyvern_present_test PRIVATE ..)
  target_compile_features(wyvern_present_test PRIVATE cxx_std_20)
  target_link_libraries(wyvern_present_test PRIVATE wyvern_host_backend)
  add_test(NAME wyvern_present_test COMMAND wyvern_present_test)
endif()
