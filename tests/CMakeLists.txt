cmake_minimum_required(VERSION 3.28...3.30)

project(tapeloop-tests LANGUAGES CXX)

option(TAPELOOP_FUZZ "Build the libFuzzer harnesses (Clang only)" OFF)

if(TAPELOOP_FUZZ)
  if(NOT CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
    message(FATAL_ERROR "The fuzz harnesses need LLVM Clang, which ships libFuzzer")
  endif()
  # Everything is instrumented for libFuzzer's coverage feedback and runs under ASan and
  # UBSan; only the harnesses link libFuzzer itself.
  add_compile_options(
    -fsanitize=fuzzer-no-link,address,undefined
    -fno-sanitize-recover=undefined
    -fno-omit-frame-pointer
  )
  add_link_options(-fsanitize=address,undefined)
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

include(FetchContent)

FetchContent_Declare(
  Catch2
  URL https://github.com/catchorg/Catch2/archive/refs/tags/v3.16.0.tar.gz
  URL_HASH SHA256=0957cae5821b17ce07f0833aaa52b5137643a8382203221f363a8303c109af34
  SYSTEM
)
FetchContent_MakeAvailable(Catch2)

# Warnings inside Catch2 are not ours to fix.
set_target_properties(Catch2 Catch2WithMain PROPERTIES COMPILE_WARNING_AS_ERROR OFF)

add_subdirectory(../src/core core)
# Counts the segment files a scan looks up, for a test that bounds a scan's lookups
# without timing it.
target_compile_definitions(tapeloop-core PUBLIC TAPELOOP_COUNT_LOOKUPS)
# Counts what a parameter set lookup compares, for a test that must fail rather than hang
# when a lookup reads the whole configuration again, and the names compared to group
# replays by broadcast and the tags, ids and manifests the library compares, and the places
# looked at to find audio, for tests that bound them.
target_compile_definitions(tapeloop-core PUBLIC TAPELOOP_COUNT_COMPARISONS)
# The tests follow the writes and flushes of the core's files and the flushes of its
# directories, and make a file system call fail or race it as file systems and other
# writers can, through hooks that the plugin is built without.
target_compile_definitions(tapeloop-core PUBLIC TAPELOOP_FILE_HOOK)

add_executable(tapeloop-core-tests)
target_sources(
  tapeloop-core-tests
  PRIVATE
    core/AacConfigTests.cpp
    core/AirAudioChoiceTests.cpp
    core/AllocationCounter.cpp
    core/AllocationCounter.hpp
    core/AllocationCounterTests.cpp
    core/AudioBlockTests.cpp
    core/AudioChunkTests.cpp
    core/AudioClockTests.cpp
    core/AudioEncoderTests.cpp
    core/AudioFeedTests.cpp
    core/AudioFillerTests.cpp
    core/AudioIntakeTests.cpp
    core/AudioRecording.hpp
    core/AudioRingTests.cpp
    core/AudioRunTests.cpp
    core/AudioSliceTests.cpp
    core/AudioTimelineTests.cpp
    core/AudioWindowTests.cpp
    core/BroadcastGroupsTests.cpp
    core/BufferBudgetTests.cpp
    core/BufferLifecycleTests.cpp
    core/BufferSettingsTests.cpp
    core/CapturedAudioTests.cpp
    core/ClaimHookScope.hpp
    core/ClipAudioTests.cpp
    core/ClipTests.cpp
    core/CopiedGops.hpp
    core/Crc32cTests.cpp
    core/DecodePlannerTests.cpp
    core/EncoderPolicyTests.cpp
    core/FailurePacerTests.cpp
    core/FakeAudioEncoder.hpp
    core/FakeDecoder.hpp
    core/FifoWatchdog.hpp
    core/FileIoTests.cpp
    core/GopReaderAudioTests.cpp
    core/GopReaderTests.cpp
    core/GopTests.cpp
    core/HeldFiles.hpp
    core/LeaseHolder.hpp
    core/MediaTimeTests.cpp
    core/MomentCutterTests.cpp
    core/MutePolicyTests.cpp
    core/NalUnitWriter.hpp
    core/ParameterSetsTests.cpp
    core/PlayheadTests.cpp
    core/RawAudioRingTests.cpp
    core/ReplayExportTests.cpp
    core/ReplayFormatTests.cpp
    core/ReplayLibraryTests.cpp
    core/ReplayNamesTests.cpp
    core/ReplayPlayerStateTests.cpp
    core/ReplaySizeTests.cpp
    core/ReplayStorageTests.cpp
    core/ReplayStoreTests.cpp
    core/ReplayWriterAudioTests.cpp
    core/ReplayWriterTests.cpp
    core/SourceBufferTests.cpp
    core/StoredAudioTests.cpp
    core/StoredReplays.hpp
    core/StoreStall.hpp
    core/SyntheticEncoder.hpp
    core/TempDirectory.hpp
    core/TextTests.cpp
    core/ViewMemoryTests.cpp
)
# Every core object goes into the test binary, tested or not, so that coverage also
# reports a core file nothing calls yet.
target_link_libraries(tapeloop-core-tests PRIVATE "$<LINK_LIBRARY:WHOLE_ARCHIVE,tapeloop-core>" Catch2::Catch2WithMain)
tapeloop_core_warnings(tapeloop-core-tests)

enable_testing()
list(APPEND CMAKE_MODULE_PATH "${catch2_SOURCE_DIR}/extras")
include(Catch)
catch_discover_tests(tapeloop-core-tests)

# The plugin's obs_log, which is C. The fuzz build leaves it out: its instrumentation
# flags are for Clang, and its C compiler is the system's, for FFmpeg.
if(NOT TAPELOOP_FUZZ)
  enable_language(C)
  add_subdirectory(plugin)
endif()

if(TAPELOOP_FUZZ)
  # The replay readers are fuzzed through to the FFmpeg the plugin links, which is built
  # with the C compiler: the preset names the system's, as in the libobs harness, so that
  # both share one build.
  enable_language(C)
  include("${CMAKE_CURRENT_SOURCE_DIR}/../cmake/ffmpeg/ffmpeg.cmake")
  tapeloop_add_ffmpeg()
  add_subdirectory(../src/decode decode)
  add_subdirectory(fuzz)
endif()
