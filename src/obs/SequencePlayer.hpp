// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

#include "core/AirAudioChoice.hpp"
#include "core/AudioSlice.hpp"
#include "core/BufferSettings.hpp"
#include "core/Gop.hpp"
#include "core/ReplayFormat.hpp"
#include "core/ReplayLibrary.hpp"
#include "core/ReplayPlayerState.hpp"
#include "core/ReplaySequence.hpp"
#include "core/ReplayStore.hpp"
#include "core/ReplayWriter.hpp"
#include "obs/AirComposition.hpp"
#include "obs/ReplayPlayer.hpp"

#include <obs.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace tapeloop::obs {

class AirAudio;
class ProgramMuter;

// Plays the shown sources of one replay after another through a replay source of its
// own, as a ReplayPlayerState decides: each source from the first frame of its clip at
// the speed the last one had, the next one once the clip played forward to its end, and
// back to live after the last. The last picture of a source stays on air until the next
// one has a picture to show, and the first source waits through the intro paused on its
// first frame, so that the intro gives way to a picture as well. An AirComposition shows
// each part on air: the intro and outro when there are any, the replay source in between,
// and the way back. With nothing on air, the library's current replay is cued: the replay
// source holds the clip of the first source it would show, paused on its first frame at
// real time, for a look at it off air and for the controls, and nothing of it goes on the
// channel. Once the way back is over the current replay is cued again, and with none
// nothing is loaded. What it needs from disk, the index of a replay whose footage is not in
// the buffers any more, the store reads ahead once the replay is the library's current one,
// on air or not. Everything here runs on the UI thread, which never waits for a read,
// except the player's controls, which may come from anywhere. A clip's end is seen on the
// graphics thread and handed to the UI thread, which ignores it once the source it was for
// is no longer on air or someone moved the playhead off the end.
class SequencePlayer : private AirListener {
public:
	// Plays the library's replays, read by the store, and both outlive it. Creates the
	// replay source; source() is null when that fails, and nothing plays.
	SequencePlayer(const ReplayLibrary &library, ReplayStore &store);
	~SequencePlayer() override;

	SequencePlayer(const SequencePlayer &) = delete;
	SequencePlayer &operator=(const SequencePlayer &) = delete;
	SequencePlayer(SequencePlayer &&) = delete;
	SequencePlayer &operator=(SequencePlayer &&) = delete;

	// Private, valid while the sequence player is.
	obs_source_t *source() const noexcept { return source_; }
	// For the controls of the replay on air; null without a source.
	ReplayPlayer *player() const noexcept { return player_; }
	const ReplayPlayerState &state() const noexcept { return state_; }
	const AirComposition &air() const noexcept { return air_; }

	// The memory the replay source may keep decoded frames in, as its player's
	// setCacheSize() says.
	void setDecodedCache(int64_t mib) noexcept
	{
		if (player_) {
			player_->setCacheSize(mib);
		}
	}
	// The tracks of OBS's audio that replays play on, as kAllReplayTracks has them. On air it
	// counts from the next audio OBS mixes, what it already waits to mix included.
	void setAudioTracks(uint32_t tracks) noexcept { obs_source_set_audio_mixers(source_, tracks); }
	// How the next replay goes on air and back, as AirComposition's setSettings() says.
	void setAir(const AirSettings &settings) { air_.setSettings(settings); }
	// The user's transitions; null, or one that outlives the sequence player.
	void setTransitions(const TransitionCatalog *catalog) noexcept { air_.setCatalog(catalog); }
	// Null, or one that outlives the sequence player.
	void setMuter(ProgramMuter *muter) noexcept { muter_ = muter; }
	ProgramMuter *muter() const noexcept { return muter_; }

	// As ReplayPlayerState's, live while a replay plays. Off air, the cue follows the
	// first source shown.
	void setEntries(std::vector<SequenceEntry> entries);
	bool move(size_t from, size_t to);
	bool setShown(std::string_view sourceKey, bool shown);

	// Puts the library's replay on air. Its sources the list does not have yet join it at
	// the end, shown, by name. A source with fewer than two frames has nothing to play and
	// is left out. False while closed or a replay is on air, while another source holds
	// the channel the replay goes on air through or takes it during this call, for an
	// unknown or damaged replay or one whose index is not read yet or cannot be, and when
	// none of its shown sources has a clip or none can be loaded. An intro plays before that
	// last is known: when none can be loaded by its end, the replay goes back to live without
	// its outro. Only the library's current replay is read ahead: another one plays while its
	// index is in memory. One that could not be read is read again for the next time it is
	// asked for. The replay cued goes on from where the playhead of its first source stands,
	// forward at the speed it has.
	bool putOnAir(uint64_t replay);
	// For a replay with its own sound, right after the putOnAir() that put it on air, which
	// leaves nothing muted. Does nothing off air or on the way back.
	void muteProgram() noexcept;
	// As putOnAir(). A replay with no audio to play goes on air without it, and what was chosen
	// stands for the next one.
	bool putOnAirWithAudio(uint64_t replay, AirAudioMode usual, AirAudio &audio);
	// Turns the audio of the replay on air on or off. The first time it comes on, it does to the
	// program what putOnAirWithAudio() would, and the same each time after. With no audio to
	// play it stays off. Does nothing off air or on the way back.
	void toggleAirAudio(AirAudioMode usual, AirAudio &audio) noexcept;
	// Whether the replay on air has its audio on, through its intro and outro too.
	bool airAudioOn() const noexcept { return airAudioOn_ && state_.phase() != AirPhase::Live; }
	// Forgotten once a replay on air has its audio on, and on close().
	void chooseAirAudio(AirAudioMode mode) noexcept { choice_.choose(mode); }
	AirAudioMode airAudio(AirAudioMode usual) const noexcept { return choice_.orElse(usual); }
	// Why the audio last asked for does not play, or not all of it. None again once a replay is
	// asked for, with its audio or not, and on close(). UnplayablePart goes as the replay leaves
	// the air or its audio is turned off, or before if audio that was only missing is read again
	// or a source without any is shown.
	AirSilence airSilence() const noexcept;
	// What the last putOnAir() found, kept for a dock that is not looking when a hotkey
	// asks. None once a later one is not refused for one of these reasons, and on close().
	// One that throws leaves the replay live with CannotPlay, as does a replay with nothing
	// to show after its intro. AlreadyOnAir goes once the replay is off air. NotReady goes
	// once the replay is read, or is not the current one any more, and becomes Unreadable if
	// it cannot be, which goes in turn once a later read works. The replay goes on air only
	// when asked again.
	AirRefusal airRefusal() const noexcept;
	// Takes the replay off air early, as ReplayPlayerState's cutShort() says. The state is the
	// next part's at once. A replay that plays its audio still shows until that has faded out
	// and OBS has mixed it, as at any other end of its last source; air() says what shows.
	void takeOffAir();
	// Ends the part on air as if it had played out.
	void skip();
	// Plays the audio of the replay on air from now on, through its sources and speeds, as
	// ReplayPlayer's startAudio() says. It lasts until stopAudio() or the end of the last
	// source: each replay goes on air silent. Nothing off air.
	void startAudio(float gain, bool slowMotion = false) noexcept;
	void startAudio(const ReplayLevel &level) noexcept { startAudio(level.gain, level.slowMotion); }
	void stopAudio() noexcept;
	// For a program already black: takes the replay off air at once, without an outro or a
	// way back, so that the whole output is black. The list stays, for the next replay.
	void programWentBlack();

	// For a scene collection that goes away: takes the replay off air at once, without
	// an outro or a way back, and forgets the list, whose sources were that collection's.
	// Nothing goes on air again until open().
	void close();
	void open() noexcept { closed_ = destroyed_; }
	bool closed() const noexcept { return closed_; }
	// For OBS shutting down: closes for good, open() included, and releases the sources
	// the composition made, which belong to other modules and must go before those are
	// unloaded.
	void destroyAir();

	// Cues the library's current replay while nothing is on air, or unloads the cue when
	// there is none to show. For whatever may change the current replay: the list, the
	// end of the way back and the end of a read cue on their own. Not while closed, nor
	// for a replay that is damaged, is not read yet, cannot be read or has no source to
	// show. On air it only has the current replay read, for the next time.
	void cueCurrent();
	// Zero and empty while nothing is cued.
	uint64_t cuedReplay() const noexcept { return cued_; }
	std::string_view cuedSource() const noexcept { return cuedSource_; }
	// The sources with a clip to play of the replay on air, its way back included, or else
	// of the library's current one, by the name they had when it was captured. OBS may not
	// have them any more. Empty until the current one is read, and while there is nothing of
	// it to play. Names and keys are as the replay's file has them, which can be any bytes,
	// with the names cut to kMaxSourceNameBytes. Valid until the next call that may change
	// the replay.
	std::span<const ReplaySource> replaySources() const noexcept;

	// The replay whose footage the player may still read: the one on air, or the one the
	// way back fades out, or else the one cued. Zero when there is none.
	uint64_t replayPlaying() const noexcept { return replay_ != 0 ? replay_ : loaded_.replay; }

	// The most the clip loaded, cued or on air, may hold in memory besides the buffers, as
	// tapeloop::playbackBytes() counts it, with the audio the player holds decoded; zero with
	// none loaded.
	uint64_t playbackBytes() const;

private:
	// The library's current replay, read ahead of its cue and of going on air.
	struct Ahead {
		// Zero for none, or for one there is nothing to read of.
		uint64_t replay = 0;
		// Null until read, the other two set before it.
		std::shared_ptr<const ReplayIndex> index;
		std::shared_ptr<const ReplayFiles> files;
		std::vector<std::vector<std::weak_ptr<const Gop>>> live;
		std::vector<std::vector<LiveAudioBlock>> liveAudio;
		// While the store reads the index. Dropped with the rest once another replay is the
		// current one, so what comes late goes nowhere.
		std::shared_ptr<const StoreRead> read;
		// The last read failed. Stands while the store reads it again.
		bool failed = false;
	};

	// What tells the memory of the clip the player holds, and its replay. On the way back it
	// outlasts replay_, files_, index_ and live_.
	struct LoadedClip {
		uint64_t replay = 0;
		// Its GOPs have no sizes until the store has written them.
		std::shared_ptr<const ReplayFiles> files;
		std::string source;
		std::vector<std::weak_ptr<const Gop>> live;
	};

	struct Task {
		std::weak_ptr<int> alive;
		SequencePlayer *player = nullptr;
		// The clip that ended, for runEnded().
		uint64_t clip = 0;
	};

	// Has the store read the library's current replay, and takes what it read.
	void lookAhead();
	void refuseChannel(uint64_t replay);
	// What follows the state's part on air, if it changed: the clip of a source, during
	// the intro the one that comes after it, or else nothing loaded, and the cue once the
	// replay is live. After the last source it waits for the end of its sound, and is called
	// again then.
	void follow();
	// Fades the audio out, and says whether the replay stays on air until it has ended.
	bool awaitSound() noexcept;
	bool soundOver() const noexcept;
	// Whether the last replay still shows, with the state live already.
	bool leaving() const noexcept { return air_.leaving() || soundDeadline_ != 0; }
	void startAudioAhead() noexcept;
	// putOnAir(), but the program stays muted if the sound of the replay before is still ending.
	bool goOnAir(uint64_t replay);
	// For both ways to have the audio on. False when there is none to play, with the program
	// left as it is.
	bool playAirAudio(AirAudioMode usual, AirAudio &audio) noexcept;
	// Of the replay on air, as far as memory tells.
	bool hasAudio() const noexcept;
	// Loads the clip of the source the intro leads to, unless it is the one carried.
	void carryFirst() noexcept;
	// Unloads the cue; uncue() also forgets the replay it looked at.
	void unloadCue() noexcept;
	void uncue() noexcept;
	// The source of playable_ that putOnAir() would show first.
	std::optional<std::string> firstShown() const;
	// Zero when it cannot be loaded.
	uint64_t load(std::string_view sourceKey, UntilReady untilReady = UntilReady::DrawNothing);
	void unloadClip() noexcept;
	// Loads the source's clip and plays it; zero when it cannot be loaded.
	uint64_t play(std::string_view sourceKey);
	// Keeps the speed of the source on air for the next one, before anything that may
	// change sources.
	void keepRate() noexcept;
	// Gives the UI thread the ends the tick saw once the pass that follows the tick is drawn,
	// for the reason AirComposition's handOver() has: the part after it can be an outro or
	// the way back.
	void handOver() noexcept;
	void onEnded(uint64_t clip);
	void onRead();
	void partEnded() override;
	void programReturns() noexcept override;
	void wentOffAir() override;
	static void handleTick(void *data, float seconds) noexcept;
	static void handleRendered(void *data) noexcept;
	// Hands the clip that ended, or zero, to the UI thread. False when there is no memory.
	bool queue(obs_task_t run, uint64_t clip) noexcept;
	static void runEnded(void *param) noexcept;
	static void runRead(void *param) noexcept;
	static void runSoundOver(void *param) noexcept;

	const ReplayLibrary &library_;
	ReplayStore &store_;
	obs_source_t *source_ = nullptr;
	ReplayPlayer *player_ = nullptr;
	ReplayPlayerState state_;
	// Before the composition, which goes off air as it is destroyed.
	ProgramMuter *muter_ = nullptr;
	AirComposition air_;
	bool closed_ = false;
	bool destroyed_ = false;
	AirRefusal refusal_ = AirRefusal::None;
	AirAudioChoice choice_;
	AirSilence silence_ = AirSilence::None;
	bool airAudioOn_ = false;
	// What the replay on air did to the program when its audio was first on, for the next time.
	std::optional<AirAudioMode> airMode_;
	Ahead ahead_;
	// The token of the part follow() last set up, and the clip it loaded for a source.
	uint64_t token_ = 0;
	uint64_t clip_ = 0;
	// The replay on air, or else the one the cue looked at last. Its files are shared with
	// the clips of its sources, which read their GOPs on the player's decoding thread.
	uint64_t replay_ = 0;
	std::shared_ptr<const ReplayFiles> files_;
	std::shared_ptr<const ReplayIndex> index_;
	std::vector<std::vector<std::weak_ptr<const Gop>>> live_;
	std::vector<std::vector<LiveAudioBlock>> liveAudio_;
	// What replaySources() gives. Outlives index_ during the way back.
	std::vector<ReplaySource> playable_;
	LoadedClip loaded_;
	uint64_t cued_ = 0;
	std::string cuedSource_;
	// The clip kept for the first source through the intro: the cued one, when the replay
	// put on air was cued and shows that source first, or one loaded for it.
	uint64_t carriedClip_ = 0;
	std::string carriedSource_;
	// What startAudio() asked for a replay whose intro waits for the sound of the one before.
	struct Audio {
		float gain = 0.0f;
		bool slowMotion = false;
	};
	std::optional<Audio> audioAhead_;
	// While follow() waits for the end of the sound: when it goes on without it, on
	// os_gettime_ns' clock. Zero while it does not wait. The UI thread sets it.
	std::atomic<uint64_t> soundDeadline_{0};
	// Whether a source of the replay on air has had its clip, and the first one it had.
	bool anyLoaded_ = false;
	uint64_t firstClip_ = 0;
	// Set while a source plays or a clip is cued, so that the graphics thread looks for its
	// end only then; an end off air is seen and ignored, so that it is not taken for a new
	// one once the clip goes on air. Relaxed is enough: the flag only gates a look at the
	// player's state, which the player's own lock orders. A stale value costs a tick's
	// delay, or an end that the UI thread checks again and ignores.
	std::atomic<bool> watching_{false};
	// The graphics thread only: the clip and end it saw last, and how many reads the store
	// had done.
	uint64_t seenClip_ = 0;
	bool seenEnded_ = false;
	// The clip whose end handOver() gives next; zero for none.
	uint64_t endedClip_ = 0;
	// The sound follow() waits for has ended, for handOver() too.
	bool soundEnded_ = false;
	uint64_t seenReads_ = 0;
	std::shared_ptr<int> alive_ = std::make_shared<int>(0);
};

} // namespace tapeloop::obs
