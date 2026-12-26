cmake_minimum_required(VERSION 3.28...3.30)

# Tests of the dock's widgets. The widgets reach OBS only through DockBackend, so these
# tests need no libobs, and on Linux no display. On Windows they run on the Qt of obs-deps,
# which the plugin's own configure downloads into .deps.
project(tapeloop-ui-tests LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(WIN32)
  file(READ "${CMAKE_CURRENT_SOURCE_DIR}/../../buildspec.json" _buildspec)
  string(JSON _qt_deps_version GET "${_buildspec}" dependencies qt6 version)
  set(TAPELOOP_QT_DIR "" CACHE PATH "Qt of obs-deps; empty for the one of buildspec.json in .deps")
  # Worked out again on every configure, so that it follows a version bump. A cached Qt6_DIR
  # does not, and stops at the check below.
  set(_qt_dir "${TAPELOOP_QT_DIR}")
  if(NOT _qt_dir)
    set(_qt_dir "${CMAKE_CURRENT_SOURCE_DIR}/../../.deps/obs-deps-qt6-${_qt_deps_version}-x64")
  endif()
  cmake_path(ABSOLUTE_PATH _qt_dir NORMALIZE)
  if(NOT EXISTS "${_qt_dir}/lib/cmake/Qt6/Qt6Config.cmake")
    message(FATAL_ERROR "${_qt_dir} holds no Qt: configure the plugin first")
  endif()
  # Never another Qt of the machine.
  find_package(Qt6 REQUIRED COMPONENTS Widgets PATHS "${_qt_dir}" NO_DEFAULT_PATH)
  # A Qt6_DIR given or cached is taken without looking at PATHS, and so is that of each module.
  foreach(_qt_module IN ITEMS Core Gui Widgets)
    get_target_property(_qt_dll Qt6::${_qt_module} IMPORTED_LOCATION_RELWITHDEBINFO)
    if(NOT _qt_dll STREQUAL "${_qt_dir}/bin/Qt6${_qt_module}.dll")
      message(FATAL_ERROR "Found ${_qt_dll}, not the one in ${_qt_dir}: configure again with --fresh")
    endif()
  endforeach()
  message(STATUS "Dock tests on Qt ${Qt6_VERSION}, ${_qt_dir}")
  # As the plugin's own Windows build has them (cmake/windows/compilerconfig.cmake).
  add_compile_definitions(UNICODE _UNICODE _CRT_SECURE_NO_WARNINGS _CRT_NONSTDC_NO_WARNINGS)
  add_compile_options(
    /utf-8
    /Zc:__cplusplus
    /Zc:preprocessor
    /MP
    /Zc:char8_t-
  )
else()
  find_package(Qt6 REQUIRED COMPONENTS Widgets)
endif()

include(FetchContent)

FetchContent_Declare(
  Catch2
  URL https://github.com/catchorg/Catch2/archive/refs/tags/v3.16.0.tar.gz
  URL_HASH SHA256=0957cae5821b17ce07f0833aaa52b5137643a8382203221f363a8303c109af34
  SYSTEM
)
FetchContent_MakeAvailable(Catch2)

# Warnings inside Catch2 are not ours to fix.
set_target_properties(Catch2 PROPERTIES COMPILE_WARNING_AS_ERROR OFF)

add_subdirectory(../../src/core core)

add_executable(tapeloop-ui-tests)
target_sources(
  tapeloop-ui-tests
  PRIVATE
    ../../src/ui/AirSettingsDialog.cpp
    ../../src/ui/AirSettingsDialog.hpp
    ../../src/ui/DockBackend.hpp
    ../../src/ui/DockText.cpp
    ../../src/ui/DockText.hpp
    ../../src/ui/MiniPlayer.cpp
    ../../src/ui/MiniPlayer.hpp
    ../../src/ui/PictureSurface.hpp
    ../../src/ui/PlayerPicture.cpp
    ../../src/ui/PlayerPicture.hpp
    ../../src/ui/SourceSettingsDialog.cpp
    ../../src/ui/SourceSettingsDialog.hpp
    ../../src/ui/TapeloopDock.cpp
    ../../src/ui/TapeloopDock.hpp
    DockTests.cpp
    FakeBackend.hpp
    FakeSurface.hpp
    LocaleText.cpp
    LocaleText.hpp
    main.cpp
    PictureTests.cpp
)
target_include_directories(tapeloop-ui-tests PRIVATE ../../src)
target_compile_definitions(
  tapeloop-ui-tests
  PRIVATE TAPELOOP_LOCALE_FILE="${CMAKE_CURRENT_SOURCE_DIR}/../../data/locale/en-US.ini"
)
target_link_libraries(tapeloop-ui-tests PRIVATE tapeloop-core Qt6::Widgets Catch2::Catch2)
tapeloop_core_warnings(tapeloop-ui-tests)

enable_testing()
list(APPEND CMAKE_MODULE_PATH "${catch2_SOURCE_DIR}/extras")
include(Catch)
if(WIN32)
  target_compile_definitions(tapeloop-ui-tests PRIVATE TAPELOOP_QT_DIR="${_qt_dir}")
  # For the platform's events, see main.cpp. Only the tests use Qt's private headers.
  target_link_libraries(tapeloop-ui-tests PRIVATE Qt6::GuiPrivate)
  catch_discover_tests(tapeloop-ui-tests TEST_SPEC "~[picture]~[window]" DL_PATHS "${_qt_dir}/bin")
  # The picture lives on native windows, which Qt's minimal platform does not have, and the
  # mini player's window does not fit its screen of 240x320.
  catch_discover_tests(
    tapeloop-ui-tests
    TEST_SPEC "[picture],[window]"
    DL_PATHS "${_qt_dir}/bin"
    PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=windows"
  )
else()
  catch_discover_tests(tapeloop-ui-tests)
endif()
