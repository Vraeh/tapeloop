# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

# CMake plugin version module

include_guard(GLOBAL)

# tapeloop_version_numbers: Sets <out> to the list "X;Y;Z" of a version that is X.Y.Z,
# X.Y.Z-alpha.N, X.Y.Z-beta.N or X.Y.Z-rc.N, and to an empty string for anything else.
# Numbers have no leading zeros and N starts at 1.
function(tapeloop_version_numbers version out)
  set(number "(0|[1-9][0-9]*)")
  if(version MATCHES "^${number}\\.${number}\\.${number}(-(alpha|beta|rc)\\.[1-9][0-9]*)?$")
    set(${out} "${CMAKE_MATCH_1};${CMAKE_MATCH_2};${CMAKE_MATCH_3}" PARENT_SCOPE)
  else()
    set(${out} "" PARENT_SCOPE)
  endif()
endfunction()
