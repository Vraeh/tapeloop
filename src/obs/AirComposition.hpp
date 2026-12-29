// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

#include "core/BufferSettings.hpp"
#include "core/ReplayPlayerState.hpp"
#include "core/ReplayStore.hpp"

#include <obs.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace tapeloop::obs {

// The output channel a replay goes on air through. Channels draw in order over the
// program on channel 0. The frontend keeps 1 to 6 for its audio devices, and the
// downstream keyer plugin starts at 7.
inline constexpr uint32_t kAirChannel = 32;

// How long the part on air stays there for the first frame of a video outro, which takes a
// few frames of OBS. One that takes this long may never have any.
inline constexpr std::chrono::milliseconds kOutroWait{1000};

// What one of the user's transitions is made of, so that a copy of it can be made.
struct TransitionTemplate {
	std::string id;
	std::string settingsJson;

	bool operator==(const TransitionTemplate &) const = default;
};

// The transitions the user has in OBS, looked up by name on the UI thread.
class TransitionCatalog {
public:
	TransitionCatalog() = default;
	virtual ~TransitionCatalog() = default;

	TransitionCatalog(const TransitionCatalog &) = delete;
	TransitionCatalog &operator=(const TransitionCatalog &) = delete;
	TransitionCatalog(TransitionCatalog &&) = delete;
	TransitionCatalog &operator=(TransitionCatalog &&) = delete;

	virtual std::optional<TransitionTemplate> find(const std::string &name) const = 0;
	virtual std::vector<std::string> names() const = 0;
};

// Told on the UI thread what the composition saw happen on its own.
class AirListener {
public:
	AirListener() = default;
	virtual ~AirListener() = default;

	AirListener(const AirListener &) = delete;
	AirListener &operator=(const AirListener &) = delete;
	AirListener(AirListener &&) = delete;
	AirListener &operator=(AirListener &&) = delete;

	// The outro that show() held back is on air now, and what was there is not.
	virtual void outroShown() = 0;
	// The intro or outro on air played out, or OBS gave up on its file, for an outro perhaps
	// while show() still held it back.
	virtual void partEnded() = 0;
	// The composition is off air: the way back finished, or another source took the
	// channel, which show() can find as well, so this may come from inside that call.
	virtual void wentOffAir() = 0;
};

// Puts the parts of a replay on air over the program, on a channel of its own, and takes
// them off, without touching the user's scenes: the intro, the replay and the outro, each
// from the transition into air when nothing was on air and by a cut from the part before
// otherwise, and the way back to live through a transition of its own. The transitions
// are private copies of the user's picked ones, made ahead of the first use because they
// read their settings on a later tick and open their own video on a thread, and the intro
// and outro private media or image sources, all made and released here. Whether the file
// of an intro or outro is there is for the store to look, and its source is made once it
// was found. Everything runs on the UI thread except the signals, the tick and what
// follows the pass, which only note what they saw for the UI thread to act on, and the
// drawing of an outro off air until it is cut to.
class AirComposition {
public:
	// Shows this source as the replay. All three outlive the composition.
	AirComposition(obs_source_t *replay, ReplayStore &store, AirListener &listener,
		       std::chrono::milliseconds outroWait = kOutroWait);
	~AirComposition();

	AirComposition(const AirComposition &) = delete;
	AirComposition &operator=(const AirComposition &) = delete;
	AirComposition(AirComposition &&) = delete;
	AirComposition &operator=(AirComposition &&) = delete;

	// Null, or one that outlives the composition. Without it, or for a name it does not
	// have, the transitions are OBS's fade.
	void setCatalog(const TransitionCatalog *catalog) noexcept { catalog_ = catalog; }
	// The names of the transitions that can be picked.
	std::vector<std::string> transitionNames() const;
	// A transition's length applies the next time it is used; which transition, and the
	// intro and outro, once nothing is on air.
	void setSettings(const AirSettings &settings);
	// Brings the transitions, intro and outro up to date before a replay starts, when
	// nothing is on air: a transition edited in OBS is made again, and an intro or outro
	// whose file was missing is looked for again, for the next replay, as this one does
	// not wait for the look. One that showed nothing is looked for in the same way, and made
	// again for this one if OBS gave up on its file, found no picture in it or stopped in the
	// middle, as OBS opens it only when the source is made. One still opening, or that opened
	// too late, is kept. Blocks for a moment only when a transition was just made and is not
	// ready, or when the intro was made again and OBS is not done with its file.
	void prepare();
	// Makes the intro and outro whose files the store found since. Not on air, where they
	// wait until the replay is off.
	void takeLooks() { applyMedia(false); }
	bool hasIntro() const noexcept { return intro_.source != nullptr; }
	bool hasOutro() const noexcept { return outro_.source != nullptr; }
	// The file of an intro or outro the settings ask for and that could not be made, empty
	// when there is none or the store has not looked yet. As of its last look, asked for
	// when the settings change, when a replay is about to go on air and when one has gone
	// off, unless that was by closing.
	std::string missingIntro() const;
	std::string missingOutro() const;
	// The file of an intro or outro that had its time on air and showed nothing, or was left
	// out as OBS gave up on its file, empty when there is none. Until it plays, it is found
	// missing, or the settings ask for another. An outro of sound alone is none. Only a video
	// tells: an image source does not say whether it could read its file.
	std::string unplayableIntro() const;
	std::string unplayableOutro() const;
	// Whether the channel is empty or holds the composition.
	bool channelFree() const;

	// Puts the part on air. Never Live, and an intro or outro only if hasIntro() or hasOutro()
	// said so before the replay started: those change only once nothing is on air. When
	// another source took the channel the composition goes off air instead, and the
	// listener hears wentOffAir(). A video outro shows nothing until its first frame is
	// decoded, so the part on air stays there until then, or for kOutroWait at most, after
	// which the outro starts over on air. The listener hears outroShown() once it took over.
	// One of sound alone is not waited for.
	// False, with nothing changed on air, for an intro or outro whose file OBS gave up on: it
	// is over, and the listener hears nothing of it.
	bool show(AirPhase part);
	// Whether show() is holding the outro back.
	bool outroPending() const noexcept { return outroPending_; }
	// Starts the way back to live, after which the listener hears wentOffAir(). False when
	// nothing is on air, and when there is no transition to go back with or another source
	// took the channel, in which case the composition is taken off at once.
	bool leave();
	// Takes the composition off air at once. The listener hears nothing. A missing intro or
	// outro is looked for again for the next replay, which none is when closing.
	void cut(bool closing = false);
	// Takes the composition off air and releases everything it made, for good. Before
	// libobs shuts down, as the sources it made belong to other modules.
	void destroy();

	bool onAir() const noexcept { return onChannel_ != nullptr; }
	bool leaving() const noexcept { return leaving_; }
	// Live once the way back started, and the part before while the outro is held back.
	AirPhase shown() const noexcept { return shown_; }
	// What the part shows: the replay, or the intro or outro made from the settings. Null
	// for Live and for a part there is nothing to show for.
	obs_source_t *partSource(AirPhase part) const noexcept;

private:
	// The intro or the outro.
	struct Media {
		const char *name = nullptr;
		obs_source_t *source = nullptr;
		// The settings the source is made from, or would be.
		AirMedia made{};
		// Until what the store found is taken.
		std::shared_ptr<const StoreRead> look{};
		bool missing = false;
		bool unplayable = false;
		// No picture came of its last time on air, with its file open, or its file stopped being
		// readable. OBS's media source then never plays it again, and does not say so.
		bool openAgain = false;
		// Sound came of it since it was made. Written by the thread that decodes it.
		std::atomic<bool> heard{false};
		// OBS cannot open its file or decode any of it, and will not try again until the source
		// is made again. Written by the source's signal.
		std::atomic<bool> gaveUp{false};
		// The source said it ended since it was made. Written by its signal.
		std::atomic<bool> ended{false};
		// Set on the graphics thread, by the pass in which libobs sees it go off air. One that is
		// back by then never does, and plays on.
		std::atomic<bool> wentOff{false};
	};

	struct Task {
		std::weak_ptr<int> alive;
		AirComposition *composition = nullptr;
		uint64_t watch = 0;
		bool lost = false;
		bool cut = false;
		// There was no frame to show as the cut was asked for.
		bool late = false;
		bool probe = false;
		bool ended = false;
	};

	// Makes the transition from the user's pick, again only when the pick changed. Left
	// null when no transition can be made. Never the one on the channel.
	void makeTransition(obs_source_t *&transition, TransitionTemplate &made, const AirTransition &wanted,
			    const char *name);
	TransitionTemplate pick(const std::string &name) const;
	void releaseTransition(obs_source_t *&transition);
	void applyTransitions();
	bool transitionReady(obs_source_t *transition) const;
	void awaitTransitions();
	// Until OBS opened the intro's file or gave up on it, or this os_gettime_ns() time.
	void awaitIntro(uint64_t giveUp) const;
	static bool showedNothing(const Media &media);
	// Has the store look again for a file that was missing or that showed nothing, when
	// asked to.
	void updateMedia(Media &media, const AirMedia &wanted, bool again);
	void makeMedia(Media &media);
	void releaseMedia(Media &media);
	void applyMedia(bool again);
	// Has OBS open the file again of one that it gave up on or that did not play as it should.
	// Whether it did.
	bool makeAgain(Media &media);
	// The intro or outro on air if it is a video, or null.
	Media *videoOnAir() noexcept;
	// Notes whether the video on air, whose time is over, showed anything.
	void judgeVideo();
	// Whether OBS said that the play on air ended, and not long before its length.
	bool playedOut(obs_source_t *video);
	void noteUnplayable(Media &media);
	bool holdsChannel() const;
	// Whether the channel holds anything but what the composition put there, in which case
	// the composition goes off air and leaves it. Checked before each write, so that the
	// tick that would tell is not waited for. libobs cannot write a channel only if it is
	// unchanged, so a source that takes it right after this is still overwritten.
	bool channelLost();
	void takeChannel(obs_source_t *source);
	// Leaves the transition showing that source, or nothing, and ends a run it was on as
	// running out would, so a watch still on it sees the stop.
	void endTransition(obs_source_t *transition, obs_source_t *showing);
	// Starts a new watch, which makes whatever the last one saw stale: the end of this
	// media, the stop of this transition, or the deadline, whichever comes first. Zero
	// for no deadline. Every way for a part to leave the air comes through here first.
	void watch(obs_source_t *media, obs_source_t *transition, uint64_t deadline);
	// From the part before to this source, on the channel or in the transition there.
	void cutTo(obs_source_t *target);
	// Starts the outro off air for cutToOutro() to follow. False, with nothing changed,
	// when memory runs out.
	bool holdOutro();
	void cutToOutro(bool late);
	// Lets go of what holding the outro back took, whether or not it went on air.
	void endHold();
	// Starts the outro's video, which is showing, from the beginning.
	void startOutro();
	// Once nothing shows the outro any more, as a stopped video loses its picture. One whose
	// file is still to open is stopped once it has, which the tick asks for.
	void stopOutro();
	// Empties the channel too when asked and it still holds what the composition put
	// there.
	void offAir(bool emptyChannel, bool closing = false);

	// Gives the UI thread what the tick saw, once the pass that follows the tick is drawn. A
	// transition places what it shows as it ticks, so a part it is set to between a tick
	// and its pass is drawn by that pass where the part before was, or not at all. Told
	// right after a pass, the UI thread has the time until the next tick to cut. A skip by
	// hand comes whenever it comes, so now and then one still has a pass drawn like that.
	void handOver() noexcept;
	void onTask(const Task &task);
	void probeDuration();
	// The watch in which the outro held back has a frame of the play it was started for,
	// zero for none. On the graphics thread, ahead of the sources' ticks.
	uint64_t readyWatch();

	static void handleTick(void *data, float seconds) noexcept;
	static void handleRender(void *data, uint32_t width, uint32_t height) noexcept;
	static void handleRendered(void *data) noexcept;
	static void runTask(void *param) noexcept;
	static void handleChannelChange(void *data, calldata_t *call) noexcept;
	static void handleMediaStarted(void *data, calldata_t *call) noexcept;
	static void handleMediaEnded(void *data, calldata_t *call) noexcept;
	static void noteEnd(Media &media, obs_source_t *source) noexcept;
	static void noteMediaEnded(void *data, calldata_t *call) noexcept;
	static void noteHeard(void *data, obs_source_t *source, const audio_data *audio, bool muted) noexcept;
	static void noteWentOff(void *data, calldata_t *call) noexcept;
	static void handleTransitionStop(void *data, calldata_t *call) noexcept;

	obs_source_t *replay_ = nullptr;
	ReplayStore &store_;
	AirListener &listener_;
	const std::chrono::milliseconds outroWait_;
	const TransitionCatalog *catalog_ = nullptr;
	AirSettings settings_;
	bool destroyed_ = false;

	// The UI thread only.
	obs_source_t *in_ = nullptr;
	obs_source_t *out_ = nullptr;
	TransitionTemplate inMade_;
	TransitionTemplate outMade_;
	Media intro_{.name = "Tapeloop intro"};
	Media outro_{.name = "Tapeloop outro"};
	obs_source_t *onChannel_ = nullptr;
	AirPhase shown_ = AirPhase::Live;
	bool leaving_ = false;
	// The video last shown counts as unreadable if nothing came of it by then.
	uint64_t giveUpAt_ = 0;
	bool outroPending_ = false;
	// Started, and not stopped since.
	bool outroStarted_ = false;
	// libobs may not have seen what went off air go inactive before this tick.
	uint64_t goneSeenAtTick_ = 0;
	// A transition was made and going on air has not yet waited for it.
	bool settling_ = false;
	uint64_t madeAtTick_ = 0;

	// What the signals and the tick share with the UI thread, which alone changes watch_.
	// No libobs call is made while it is held: the channel signal comes with libobs's
	// channel lock held.
	std::mutex mutex_;
	uint64_t watch_ = 0;
	obs_source_t *watchedMedia_ = nullptr;
	bool outroWatched_ = false;
	bool started_ = false;
	// os_gettime_ns() times at which the media said so, zero for not yet. A single frame can end
	// before it starts.
	uint64_t startedAt_ = 0;
	uint64_t endedAt_ = 0;
	bool probe_ = false;
	bool ended_ = false;
	// The outro said it ended with no picture yet, which may be the end of its last stop. It
	// did end if its time stands still.
	bool blindEnd_ = false;
	// In milliseconds, as libobs gives it.
	int64_t time_ = 0;
	// os_gettime_ns() time; zero before the video was asked for its time.
	uint64_t stillSince_ = 0;
	obs_source_t *watchedTransition_ = nullptr;
	bool stopped_ = false;
	// os_gettime_ns() time; zero for none.
	uint64_t deadline_ = 0;
	// The deadline asks the video its length and its time again rather than ending it.
	bool reprobe_ = false;
	// The outro held back, for the graphics thread, which may still be at it when the UI
	// thread releases its own.
	std::shared_ptr<obs_source_t> held_;
	// The cut to it has not been asked for, and the deadline is the cut's.
	bool cutPending_ = false;
	obs_source_t *expected_ = nullptr;
	bool onAir_ = false;
	bool lost_ = false;
	// Set while the composition is on the channel, so that the tick looks only then. Relaxed
	// is enough: the flag only gates a look at what mutex_ orders, and a stale value costs a
	// tick's delay, or a look that finds nothing to do.
	std::atomic<bool> armed_{false};
	std::atomic<uint64_t> ticks_{0};
	// The outro is stopped once its file is open. Set by the UI thread alone.
	std::atomic<bool> stopOwed_{false};
	// Set while held_ is, for the render as armed_ is for the tick.
	std::atomic<bool> holding_{false};
	// Where the outro held back is drawn: the graphics thread only, until destroy().
	gs_texrender_t *offAirTarget_ = nullptr;
	// The graphics thread only: what handOver() gives next.
	std::unique_ptr<Task> seen_;

	std::shared_ptr<int> alive_ = std::make_shared<int>(0);
};

} // namespace tapeloop::obs
