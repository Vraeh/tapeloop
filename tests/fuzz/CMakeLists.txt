function(tapeloop_add_fuzzer name)
  add_executable(${name})
  target_sources(${name} PRIVATE ${ARGN} FuzzInput.hpp)
  target_link_libraries(${name} PRIVATE tapeloop-core)
  target_link_options(${name} PRIVATE -fsanitize=fuzzer)
  tapeloop_core_warnings(${name})
endfunction()

# What replay files hold, through to the FFmpeg the plugin decodes with.
function(tapeloop_add_ffmpeg_fuzzer name)
  tapeloop_add_fuzzer(${name} ${ARGN} AudioRingModel.hpp ReplayDamage.hpp StoredAudio.hpp)
  target_link_libraries(${name} PRIVATE tapeloop-decode)
endfunction()

tapeloop_add_fuzzer(source-buffer-fuzz SourceBufferFuzz.cpp AudioRingModel.hpp)
tapeloop_add_fuzzer(playhead-fuzz PlayheadFuzz.cpp)
tapeloop_add_fuzzer(decode-planner-fuzz DecodePlannerFuzz.cpp)
tapeloop_add_fuzzer(replay-player-fuzz ReplayPlayerFuzz.cpp)
tapeloop_add_fuzzer(audio-timeline-fuzz AudioTimelineFuzz.cpp)
tapeloop_add_fuzzer(audio-window-fuzz AudioWindowFuzz.cpp)
tapeloop_add_fuzzer(audio-filler-fuzz AudioFillerFuzz.cpp ../core/FakeClipAudio.hpp)
tapeloop_add_fuzzer(
  replay-format-fuzz
  ReplayFormatFuzz.cpp
  AudioRingModel.hpp
  ReplayDamage.hpp
  StoredAudio.hpp
)
tapeloop_add_fuzzer(audio-chunk-fuzz AudioChunkFuzz.cpp AudioRingModel.hpp ReplayDamage.hpp StoredAudio.hpp)
tapeloop_add_fuzzer(parameter-sets-fuzz ParameterSetsFuzz.cpp)
tapeloop_add_fuzzer(mute-journal-fuzz MuteJournalFuzz.cpp)
tapeloop_add_fuzzer(audio-clock-fuzz AudioClockFuzz.cpp)
tapeloop_add_ffmpeg_fuzzer(replay-decode-fuzz ReplayDecodeFuzz.cpp StoredReplay.hpp)
tapeloop_add_ffmpeg_fuzzer(replay-export-fuzz ReplayExportFuzz.cpp StoredReplay.hpp)
tapeloop_add_ffmpeg_fuzzer(audio-decode-fuzz AudioDecodeFuzz.cpp)
