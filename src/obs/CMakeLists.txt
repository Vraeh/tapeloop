cmake_minimum_required(VERSION 3.28...3.30)

# The glue between the core and libobs. The plugin and the libobs tests link it; the
# caller provides the OBS::libobs target.
add_library(tapeloop-obs STATIC)

target_sources(
  tapeloop-obs
  PRIVATE
    AirComposition.cpp
    AirComposition.hpp
    AirEvents.cpp
    AirEvents.hpp
    CaptureManager.cpp
    CaptureManager.hpp
    CaptureOutput.cpp
    CaptureOutput.hpp
    Composition.cpp
    Composition.hpp
    GpuPictures.hpp
    ManagerDockBackend.cpp
    ManagerDockBackend.hpp
    ObsEncoders.cpp
    ObsEncoders.hpp
    OverlayOpacity.cpp
    OverlayOpacity.hpp
    PictureRenderer.cpp
    PictureRenderer.hpp
    PreviewRenderer.cpp
    PreviewRenderer.hpp
    ProfileHotkeys.cpp
    ProfileHotkeys.hpp
    RenderAdapter.cpp
    RenderAdapter.hpp
    ReplayHotkeys.cpp
    ReplayHotkeys.hpp
    ReplayPlayer.cpp
    ReplayPlayer.hpp
    ReplaySource.cpp
    ReplaySource.hpp
    ReplayView.cpp
    ReplayView.hpp
    SequencePlayer.cpp
    SequencePlayer.hpp
    SettingsData.cpp
    SettingsData.hpp
    SourceCapture.cpp
    SourceCapture.hpp
    SourceDisplay.cpp
    SourceDisplay.hpp
    SourceLookup.cpp
    SourceLookup.hpp
    ViewRehearsal.cpp
    ViewRehearsal.hpp
)

# Pictures the decoder keeps on the GPU reach OBS through shared textures only on
# Direct3D 11.
if(WIN32)
  target_sources(tapeloop-obs PRIVATE SharedPictures.cpp SharedPictures.hpp)
endif()

target_include_directories(tapeloop-obs PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/..")
target_link_libraries(tapeloop-obs PUBLIC tapeloop-core OBS::libobs)
set_target_properties(tapeloop-obs PROPERTIES POSITION_INDEPENDENT_CODE ON)
tapeloop_core_warnings(tapeloop-obs)
