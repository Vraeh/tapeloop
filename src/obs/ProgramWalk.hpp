// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

#include "core/MutePolicy.hpp"

#include <obs.hpp>

#include <cstdint>
#include <vector>

namespace tapeloop::obs {

// The canvases that OBS mixes into its program, the main one among them. One that was
// removed is still mixed until the last of those who hold it lets go. OBS does not list the
// private canvases, so what one of those mixes is not found. A canvas holds what it shows,
// so what is said of the sources below goes for these too. Can throw std::bad_alloc.
std::vector<OBSCanvasAutoRelease> programCanvases();

bool isMainCanvas(const obs_canvas_t *canvas) noexcept;

// The sources whose sound can be in OBS's program: what each channel of those canvases
// shows, with everything on air below it, but for airChannel of the main one, where the
// replay is. It goes by where a source is and not by whether it is active, since a capture
// can hold one active that is nowhere in the program, or that is on a canvas which mixes
// only what others make active. The scenes, groups and transitions on the way come along,
// and a source in two places comes twice.
//
// OBS cannot change the scene collection while someone holds a source of it, so the caller
// lets go of these before it returns to OBS. Can throw std::bad_alloc.
std::vector<OBSSourceAutoRelease> programSources(uint32_t airChannel);

// Every source in OBS, of any type and private ones too, each once, by the same rules.
std::vector<OBSSourceAutoRelease> allSources();

// What the source is at this moment, but for what it is a copy of. Can throw std::bad_alloc.
WalkedSource walkedSource(obs_source_t *source);

} // namespace tapeloop::obs
