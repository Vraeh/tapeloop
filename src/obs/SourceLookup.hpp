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

// An input with video other than a replay view, whose buffer would hold empty pictures and
// then the replay itself.
bool capturable(obs_source_t *source);

// One of the user's inputs or scenes with video. Private sources are left out, the
// replay and the composition among them, and so are Tapeloop's replay views. A scene that
// holds a view is not: this is asked with OBS's list of scenes locked, and looking inside
// a scene takes the scene's own locks.
bool showable(obs_source_t *source);

// Whether each of these, which the caller holds, is in one of the user's scenes, hidden or
// nested ones too. "Remove" in OBS only takes a source out of a scene, so nothing else tells
// that the user is rid of one that something still holds. A scene of the user's needs no
// other scene; null and private sources are in none. Takes the locks of OBS's canvases and
// scenes, so none of them may be held.
std::vector<bool> inUserScenes(std::span<obs_source_t *const> sources);

} // namespace tapeloop::obs
