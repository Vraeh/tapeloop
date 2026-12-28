// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "obs/AirEvents.hpp"

#include "obs/CaptureManager.hpp"
#include "obs/ProgramMuter.hpp"
#include "obs/SequencePlayer.hpp"

#include <obs.hpp>

namespace tapeloop::obs {

namespace {

// OBS says nothing of Fade to Black by name, but only it runs the program's transition to
// no source at all: a scene switch always has a scene to go to.
bool programIsBlack()
{
	const OBSSourceAutoRelease program = obs_get_output_source(0);
	if (!program || obs_source_get_type(program) != OBS_SOURCE_TYPE_TRANSITION) {
		return false;
	}
	const OBSSourceAutoRelease shown = obs_transition_get_active_source(program);
	return !shown;
}

} // namespace

void handleAirEvent(AirEvent event, SequencePlayer &sequence, CaptureManager &manager, ProgramMuter &muter)
{
	switch (event) {
	case AirEvent::CollectionChanging:
		// Before OBS saves the collection for the last time, and before anything that can
		// fail.
		muter.restore();
		manager.onSceneCollectionChanging();
		// The last the frontend says before it empties every channel, which would look
		// like another source taking the replay's.
		sequence.close();
		break;
	case AirEvent::ScriptingShutdown:
		muter.restore();
		// Closing OBS says this first, once nothing can keep it open, and then clears the
		// scene collection as a change of collection does, which would stop the captures
		// with replays still to write.
		exitInOrder([&sequence] { sequence.close(); }, [&manager] { manager.onExit(); });
		break;
	case AirEvent::CollectionCleanup:
		muter.restore();
		// A collection with no file yet loads nothing, and what this one left to read would
		// be saved with it.
		muter.release();
		// Duplicating or renaming a collection says nothing before this.
		sequence.close();
		manager.onSceneCollectionCleanup();
		// A collection with no file yet loads nothing, so it starts from what the
		// cleanup left.
		sequence.setDecodedCache(manager.settings().decodedCacheMiB);
		sequence.setAudioTracks(manager.settings().replayTracks);
		sequence.setAir(manager.settings().air);
		break;
	case AirEvent::CollectionChanged:
		// OBS sends it after every collection it loads, the first one included;
		// FINISHED_LOADING comes only once.
		manager.onSceneCollectionChanged();
		sequence.open();
		sequence.cueCurrent();
		break;
	case AirEvent::Exit:
		muter.restore();
		muter.release();
		// OBS unloads its modules before it destroys the sources still held, so those
		// the composition made from other modules go now. The manager has ended already,
		// unless the frontend had saving off, when it leaves out the shutdown of scripting.
		exitInOrder([&sequence] { sequence.destroyAir(); }, [&manager] { manager.onExit(); });
		break;
	case AirEvent::BuffersStopped:
		// The program goes on, so the replay goes back to live the way the user takes it
		// off.
		sequence.takeOffAir();
		break;
	case AirEvent::ProgramTransitionStopped:
		if (programIsBlack()) {
			sequence.programWentBlack();
		} else {
			muter.programChanged();
		}
		break;
	case AirEvent::ProgramChanged:
		muter.programChanged();
		break;
	}
}

void loadCollection(obs_data_t *collection, SequencePlayer &sequence, CaptureManager &manager, ProgramMuter &muter)
{
	muter.load(collection);
	manager.load(collection);
	sequence.setDecodedCache(manager.settings().decodedCacheMiB);
	sequence.setAudioTracks(manager.settings().replayTracks);
	sequence.setAir(manager.settings().air);
	sequence.setEntries(manager.settings().sequence);
}

void saveCollection(obs_data_t *collection, CaptureManager &manager, ProgramMuter &muter)
{
	muter.save(collection);
	manager.save(collection);
}

void pollReplays(SequencePlayer &sequence, CaptureManager &manager, ProgramMuter &muter)
{
	muter.poll();
	manager.poll();
	// What the poll changed may change the current replay.
	sequence.cueCurrent();
	manager.setPlaybackBytes(sequence.playbackBytes());
}

void exitInOrder(const std::function<void()> &letGoOfAir, const std::function<void()> &endManager)
{
	try {
		letGoOfAir();
	} catch (...) {
		blog(LOG_ERROR, "[tapeloop] Letting go of the replay failed as OBS exits");
	}
	endManager();
}

} // namespace tapeloop::obs
