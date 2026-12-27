// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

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

// Plays the shown sources of one replay after another through a replay source of its own,
// as a ReplayPlayerState decides. The last picture of a source stays on air until the
// next one has a picture to show. With nothing on air, the library's current replay is
// cued: loaded, paused on its first frame, for a look at it off air and for the controls.
//
// The store reads ahead what a replay needs from disk. Everything here runs on the UI
// thread, which never waits for a read, except the player's controls, which may come from
// anywhere. A clip's end is seen on the graphics thread and handed to the UI thread,
// which ignores it once the source it was for is no longer on air or someone moved the
// playhead off the end.
class SequencePlayer : private AirListener {
public:
	// Both outlive the sequence player. source() is null when the replay source
	// cannot be made, and nothing plays.
	SequencePlayer(const ReplayLibrary &library, ReplayStore &store);
	~SequencePlayer() override;

	SequencePlayer(const SequencePlayer &) = delete;
	SequencePlayer &operator=(const SequencePlayer &) = delete;
	SequencePlayer(SequencePlayer &&) = delete;
	SequencePlayer &operator=(SequencePlayer &&) = delete;

	// A private source, valid while the sequence player is.
	obs_source_t *source() const noexcept { return source_; }
	// Null without a source.
	ReplayPlayer *player() const noexcept { return player_; }
	const ReplayPlayerState &state() const noexcept { return state_; }
	const AirComposition &air() const noexcept { return air_; }

	void setDecodedCache(int64_t mib) noexcept
	{
		if (player_) {
			player_->setCacheSize(mib);
		}
	}
	void setAir(const AirSettings &settings) { air_.setSettings(settings); }
	// Null, or one that outlives the sequence player.
	void setTransitions(const TransitionCatalog *catalog) noexcept { air_.setCatalog(catalog); }

	// As ReplayPlayerState's. Off air, the cue follows the first source shown.
	void setEntries(std::vector<SequenceEntry> entries);
	bool move(size_t from, size_t to);
	bool setShown(std::string_view sourceKey, bool shown);

	// Sources the list does not have yet join it at the end, shown, by name. False
	// when it does not go on air; airRefusal() says why, except while closed and for
	// an unknown replay. Only the library's current replay is read ahead: another one
	// plays while its index is in memory. The replay cued goes on from where its
	// playhead stands.
	bool putOnAir(uint64_t replay);
	// Why the last replay asked for did not go on air, kept for a dock that is not
	// looking when a hotkey asks. CannotPlay can also come after putOnAir() gave
	// true, when an intro ends and no source can be loaded. ChannelBusy, Damaged and
	// CannotPlay stay until the next putOnAir() or close(). NotReady becomes
	// Unreadable if the replay cannot be read. The replay goes on air only when asked
	// again.
	AirRefusal airRefusal() const noexcept;
	// As ReplayPlayerState's cutShort().
	void takeOffAir();
	// Ends the part on air as if it had played out.
	void skip();
	// For a program already black: takes the replay off air at once, without an outro
	// or a way back, so that the whole output is black.
	void programWentBlack();

	// For a scene collection that goes away: takes the replay off air at once and
	// forgets the list, whose sources were that collection's. Nothing goes on air
	// again until open().
	void close();
	void open() noexcept { closed_ = destroyed_; }
	bool closed() const noexcept { return closed_; }
	// Closes for good, open() included, and releases the sources the composition
	// made, which belong to other modules and must go before those are unloaded.
	void destroyAir();

	// Call it after anything that may change the current replay, except a change of
	// the list, the end of the way back or the end of a read, which cue by
	// themselves. On air it only has the current replay read, for the next time.
	void cueCurrent();
	// Zero and empty while nothing is cued.
	uint64_t cuedReplay() const noexcept { return cued_; }
	std::string_view cuedSource() const noexcept { return cuedSource_; }
	// The sources with something to play of the replay on air, its way back included,
	// or else of the library's current one; empty until that is read. Names and keys
	// come from the replay's file and can be any bytes. Valid until the next call
	// that may change the replay.
	std::span<const ReplaySource> replaySources() const noexcept;

	// The replay whose footage the player may still read: on air, on its way back or
	// cued. Zero when there is none.
	uint64_t replayPlaying() const noexcept { return replay_ != 0 ? replay_ : loaded_.replay; }

	// As tapeloop::playbackBytes() counts it; zero with no clip loaded.
	uint64_t playbackBytes() const;

private:
	struct Ahead {
		// Zero also when there is nothing to read of it.
		uint64_t replay = 0;
		// Null until read. The other two are set before it.
		std::shared_ptr<const ReplayIndex> index;
		std::shared_ptr<const ReplayFiles> files;
		std::vector<std::vector<std::weak_ptr<const Gop>>> live;
		// Dropped with the rest once another replay is the current one, so what
		// comes late goes nowhere.
		std::shared_ptr<const StoreRead> read;
		// Stands while the store reads it again.
		bool failed = false;
	};

	// On the way back it outlasts replay_, files_, index_ and live_.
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
		// For runEnded().
		uint64_t clip = 0;
	};

	void lookAhead();
	void refuseChannel(uint64_t replay);
	// Sets up the state's part on air, if it changed; during the intro, also the clip
	// of the source after it.
	void follow();
	// Loads the clip of the source the intro leads to, unless it is the one carried.
	void carryFirst() noexcept;
	// uncue() also forgets the replay the cue looked at.
	void unloadCue() noexcept;
	void uncue() noexcept;
	std::optional<std::string> firstShown() const;
	// Zero when it cannot be loaded.
	uint64_t load(std::string_view sourceKey, UntilReady untilReady = UntilReady::DrawNothing);
	void unloadClip() noexcept;
	// As load(), and plays it.
	uint64_t play(std::string_view sourceKey);
	// For the next source; called before anything that may change sources.
	void keepRate() noexcept;
	// Gives the UI thread the end the tick saw once the pass that follows the tick is
	// drawn, for the reason AirComposition's handOver() has.
	void handOver() noexcept;
	void onEnded(uint64_t clip);
	void onRead();
	void partEnded() override;
	void wentOffAir() override;
	static void handleTick(void *data, float seconds) noexcept;
	static void handleRendered(void *data) noexcept;
	// clip is zero for a read. False when there is no memory.
	bool queue(obs_task_t run, uint64_t clip) noexcept;
	static void runEnded(void *param) noexcept;
	static void runRead(void *param) noexcept;

	const ReplayLibrary &library_;
	ReplayStore &store_;
	obs_source_t *source_ = nullptr;
	ReplayPlayer *player_ = nullptr;
	ReplayPlayerState state_;
	AirComposition air_;
	bool closed_ = false;
	bool destroyed_ = false;
	AirRefusal refusal_ = AirRefusal::None;
	Ahead ahead_;
	// Of the part follow() last set up, and the clip loaded for a source or for the
	// cue.
	uint64_t token_ = 0;
	uint64_t clip_ = 0;
	// The replay on air, or else the one the cue looked at last. Its files are shared
	// with the clips of its sources, which read their GOPs on the player's decoding
	// thread.
	uint64_t replay_ = 0;
	std::shared_ptr<const ReplayFiles> files_;
	std::shared_ptr<const ReplayIndex> index_;
	std::vector<std::vector<std::weak_ptr<const Gop>>> live_;
	// For replaySources(). Outlives index_ during the way back.
	std::vector<ReplaySource> playable_;
	LoadedClip loaded_;
	uint64_t cued_ = 0;
	std::string cuedSource_;
	// The clip kept for the first source through the intro.
	uint64_t carriedClip_ = 0;
	std::string carriedSource_;
	// Whether a source of the replay on air has had its clip.
	bool anyLoaded_ = false;
	// So that the graphics thread looks for a clip's end only while a source plays or
	// a clip is cued. An end the cue reached is seen then, so that it is not taken
	// for a new one on air. Relaxed is enough: the flag only gates a look at the
	// player's state, which the player's own lock orders. A stale value costs a
	// tick's delay, or an end that the UI thread checks again and ignores.
	std::atomic<bool> watching_{false};
	// Graphics thread only, down to seenReads_.
	uint64_t seenClip_ = 0;
	bool seenEnded_ = false;
	// The clip whose end handOver() gives next; zero for none.
	uint64_t endedClip_ = 0;
	uint64_t seenReads_ = 0;
	std::shared_ptr<int> alive_ = std::make_shared<int>(0);
};

} // namespace tapeloop::obs
