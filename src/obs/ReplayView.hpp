// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

#include <obs.h>

#include <string>

namespace tapeloop::obs {

// A source users add to their own scenes to show the replay where they want it: every
// one draws the picture of the replay on air, fitted inside a box the size of the main
// canvas. Off air it draws nothing, so that a view left in a live scene never shows the
// replay cued nor the operator looking through it. It decodes nothing itself.
// Registered once, at module load.
inline constexpr const char *kReplayViewId = "tapeloop_replay_view";

void registerReplayView(std::string displayName);

bool isReplayView(obs_source_t *source);

// The replay source, of kReplaySourceId, the views draw while it is on air, which it is not
// until told; null for none. The source must stay valid until it is replaced or unset. The
// UI thread.
void setViewedReplay(obs_source_t *replay);
// Whether that source is on air, if it is the one the views draw. No view draws it any more
// once told that it is not. The UI thread.
void setViewedReplayOnAir(obs_source_t *replay, bool onAir);
// Unsets it if it is that source.
void unsetViewedReplay(obs_source_t *replay);

// Whether the scene holds a view anywhere in it, hidden or inside a nested scene or
// group. Takes the locks of the scenes it looks in, one after another except inside an
// input that shows scenes, so it is not to be asked with another of OBS's locks held.
bool holdsReplayView(obs_source_t *scene);

// Whether one shows when the scene does, on air or not: a hidden view does not count, nor
// one inside a hidden nested scene or group. An input counts with any view it shows, since
// OBS does not tell what it hides. Takes the locks of the scenes too.
bool showsReplayView(obs_source_t *scene);

} // namespace tapeloop::obs
