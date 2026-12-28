// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

#include "core/MutePolicy.hpp"

#include <obs.hpp>

#include <cstdint>
#include <vector>

namespace tapeloop::obs {

// The main one among them, and one that was removed until the last of those who hold it lets
// go. OBS does not list the private canvases, so what one of those mixes is not found. A canvas
// holds what it shows, so what is said of the sources below goes for these too. Can throw
// std::bad_alloc.
std::vector<OBSCanvasAutoRelease> programCanvases();

bool isMainCanvas(const obs_canvas_t *canvas) noexcept;

// What the channels of those canvases show, with everything on air below it, but for airChannel
// of the main one, where the replay is. The scenes, groups and transitions on the way come
// along, and a source in two places comes twice.
//
// OBS cannot change the scene collection while someone holds a source of it, so the caller
// lets go of these before it returns to OBS. Can throw std::bad_alloc.
std::vector<OBSSourceAutoRelease> programSources(uint32_t airChannel);

// Private ones too, each once, by the same rules.
std::vector<OBSSourceAutoRelease> allSources();

// Leaves out what it is a copy of. Can throw std::bad_alloc.
WalkedSource walkedSource(obs_source_t *source);

} // namespace tapeloop::obs
