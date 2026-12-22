cmake_minimum_required(VERSION 3.22)
project(wyvern_boost LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

set(WYVERN_BOOST_CORE_SOURCES
  boost_config.cpp
  boost_log.cpp
  quality_ladder.cpp
  render_scale_math.cpp
)

set(WYVERN_BOOST_ALL_SOURCES
  ${WYVERN_BOOST_CORE_SOURCES}
  render_scale.cpp
  android_perf.cpp
  boost_init.cpp
)

add_library(wyvern_boost STATIC ${WYVERN_BOOST_ALL_SOURCES})
target_include_directories(wyvern_boost PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}")
target_compile_options(wyvern_boost PRIVATE
  -O2
  -fvisibility=hidden
  -fvisibility-inlines-hidden
  -Wall
  -Wextra
)

if(ANDROID)
  if(TARGET preloader)
    target_link_libraries(wyvern_boost PUBLIC preloader GLESv3 EGL log dl)
  else()
    # Standalone NDK build of libwyvern_boost.a: locate preloader-android headers without
    # modifying root CMakeLists.txt or requiring online FetchContent.
    set(PL_SDK "" CACHE PATH "Path to preloader-android SDK")
    if(NOT PL_SDK)
      foreach(_cand
          "${CMAKE_CURRENT_SOURCE_DIR}/../../vendor/preloader-android"
          "${CMAKE_CURRENT_SOURCE_DIR}/../../../Wyvern-proxy/vendor/preloader-android"
          "${CMAKE_CURRENT_SOURCE_DIR}/../../../Magnet/vendor/preloader-android")
        if(EXISTS "${_cand}/include/pl/memory/Hook.hpp")
          set(PL_SDK "${_cand}")
          break()
        endif()
      endforeach()
    endif()
    if(NOT EXISTS "${PL_SDK}/include/pl/memory/Hook.hpp")
      message(FATAL_ERROR "preloader-android headers not found; pass -DPL_SDK=/path/to/preloader-android")
    endif()
    target_include_directories(wyvern_boost PRIVATE "${PL_SDK}/include")
    target_link_libraries(wyvern_boost PUBLIC GLESv3 EGL log dl)
  endif()
else()
  # Host build: compile and register unit tests for config parsing, quality ladder, and render-scale math.
  option(WYVERN_BOOST_BUILD_TESTS "Build Wyvern Boost host unit tests" ON)
  if(WYVERN_BOOST_BUILD_TESTS)
    include(CTest)
    add_executable(wyvern_boost_tests tests/boost_tests.cpp)
    target_link_libraries(wyvern_boost_tests PRIVATE wyvern_boost)
    target_compile_options(wyvern_boost_tests PRIVATE -O1 -g -Wall -Wextra -Werror)
    add_test(NAME wyvern_boost_tests COMMAND wyvern_boost_tests)
  endif()
endif()
