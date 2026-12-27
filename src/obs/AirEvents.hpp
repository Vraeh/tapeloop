// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

#include <obs.h>

#include <functional>

namespace tapeloop::obs {

class CaptureManager;
class SequencePlayer;

enum class AirEvent {
	CollectionChanging,
	ScriptingShutdown,
	CollectionCleanup,
	CollectionChanged,
	Exit,
	BuffersStopped,
	ProgramTransitionStopped,
};

// UI thread. Apart from the frontend bridge because the libobs tests have no frontend to
// run the bridge with.
void handleAirEvent(AirEvent event, SequencePlayer &sequence, CaptureManager &manager);

void loadCollection(obs_data_t *collection, SequencePlayer &sequence, CaptureManager &manager);

// Every second, on the UI thread.
void pollReplays(SequencePlayer &sequence, CaptureManager &manager);

// A failure in the first step is logged and the second still runs, as the frontend goes
// away whatever happens here.
void exitInOrder(const std::function<void()> &letGoOfAir, const std::function<void()> &endManager);

} // namespace tapeloop::obs
