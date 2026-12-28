# Writes replays with the core of this checkout and reads them back with an older one's.
# Both cores are targets of the same name, so .github/scripts/check-old-reader configures
# this once for each, with TAPELOOP_CORE as the core to link, and builds one program.
cmake_minimum_required(VERSION 3.28...3.30)

project(tapeloop-compat LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

add_subdirectory("${TAPELOOP_CORE}" core)

add_executable(write-replays EXCLUDE_FROM_ALL Listing.hpp WriteReplays.cpp)
target_include_directories(write-replays PRIVATE ../core)

# It has to build against the older core, so it uses nothing that came later.
add_executable(read-replays EXCLUDE_FROM_ALL Listing.hpp ReadReplays.cpp)

foreach(program IN ITEMS write-replays read-replays)
  target_link_libraries(${program} PRIVATE tapeloop-core)
  tapeloop_core_warnings(${program})
  set_target_properties(${program} PROPERTIES COMPILE_WARNING_AS_ERROR ON)
endforeach()
