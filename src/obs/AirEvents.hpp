// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

#include <obs.h>

#include <functional>

namespace tapeloop::obs {

class CaptureManager;
class ProgramMuter;
class SequencePlayer;

// What the frontend says, or the buffers do, that a replay on air has to answer.
enum class AirEvent {
	CollectionChanging,
	ScriptingShutdown,
	CollectionCleanup,
	CollectionChanged,
	Exit,
	BuffersStopped,
	ProgramTransitionStopped,
	// Also when the frontend puts copies of its own there, as studio mode does.
	ProgramChanged,
};

// Answers the event, on the UI thread. Apart from the frontend bridge because the libobs
// tests have no frontend to run the bridge with.
void handleAirEvent(AirEvent event, SequencePlayer &sequence, CaptureManager &manager, ProgramMuter &muter);

// Loads the settings of the scene collection into the manager, and into the sequence the
// memory for decoded frames, the audio tracks, the way a replay goes on air and the dock's
// list. Before them, as they can fail to load, it gives back what a crash or a close during a
// replay left muted.
void loadCollection(obs_data_t *collection, SequencePlayer &sequence, CaptureManager &manager, ProgramMuter &muter);

// If the settings fail to save, what is muted is still in the collection.
void saveCollection(obs_data_t *collection, CaptureManager &manager, ProgramMuter &muter);

// What the bridge does every second, on the UI thread.
void pollReplays(SequencePlayer &sequence, CaptureManager &manager, ProgramMuter &muter);

// The two steps of OBS's exit, in order. A failure letting go of the replay is logged and
// the manager still ends, as the frontend goes away whatever happens here.
void exitInOrder(const std::function<void()> &letGoOfAir, const std::function<void()> &endManager);

} // namespace tapeloop::obs
