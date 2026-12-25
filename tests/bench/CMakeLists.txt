cmake_minimum_required(VERSION 3.28...3.30)

# Measures what FFmpeg's AAC encoder and decoder cost, for the audio of replays.
project(tapeloop-bench LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

include("${CMAKE_CURRENT_SOURCE_DIR}/../../cmake/ffmpeg/ffmpeg.cmake")
tapeloop_add_ffmpeg()

# Only for tapeloop_core_warnings(): the benchmark links nothing of the core.
add_subdirectory(../../src/core core EXCLUDE_FROM_ALL)

add_executable(tapeloop-aac-bench)
target_sources(
  tapeloop-aac-bench
  PRIVATE AacBench.cpp Machine.cpp Machine.hpp Signal.cpp Signal.hpp
)
target_include_directories(tapeloop-aac-bench PRIVATE ../../src)
target_link_libraries(tapeloop-aac-bench PRIVATE FFmpeg::avcodec)
tapeloop_core_warnings(tapeloop-aac-bench)
