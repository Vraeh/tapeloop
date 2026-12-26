// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

#include <obs.hpp>

#include <string>

namespace tapeloop::obs {

// The source with this UUID, one removed from OBS included while someone still holds it.
// Null when there is none.
OBSSourceAutoRelease sourceByUuid(const std::string &uuid);

} // namespace tapeloop::obs
