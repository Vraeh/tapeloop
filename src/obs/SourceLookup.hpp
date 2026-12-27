// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

#include <obs.hpp>

#include <span>
#include <vector>

namespace tapeloop::obs {

// The source with this UUID, removed and private ones included. libobs reads a whole
// UUID's length from the key it is given, whatever the key's own length, and gives
// sources UUIDs of that length only. Saved settings can hold any string, so a key of
// another length, or null, is a source not found.
OBSSourceAutoRelease sourceByUuid(const char *uuid);

// An input with video other than a replay view, which draws nothing until a replay is on
// air: its buffer would hold empty pictures, and then the replay itself.
bool capturable(obs_source_t *source);

// One of the user's inputs or scenes with video. Private sources are left out, the
// replay and the composition among them, and so are Tapeloop's replay views. A scene that
// holds a view is not: this is asked with OBS's list of scenes locked, and looking inside
// a scene takes the scene's own locks.
bool showable(obs_source_t *source);

// Whether each of these, which the caller holds, is in one of the user's scenes. "Remove"
// in OBS takes a source out of a scene and nothing more: one that something still holds
// lives on, with nothing else to tell that the user is rid of it. A hidden item counts,
// and so does one in a group or in a nested scene; a scene of the user's needs no other
// scene. Null and private sources are in none. Takes the locks of OBS's canvases and
// scenes one after another, so none of them may be held.
std::vector<bool> inUserScenes(std::span<obs_source_t *const> sources);

} // namespace tapeloop::obs
