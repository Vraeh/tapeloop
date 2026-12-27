// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

#include "core/BufferSettings.hpp"
#include "core/ReplayPlayerState.hpp"
#include "core/ReplayStore.hpp"

#include <obs.h>

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace tapeloop::obs {

// Channels draw in order over the program on channel 0. The frontend keeps 1 to 6 for its
// audio devices, and the downstream keyer plugin starts at 7.
inline constexpr uint32_t kAirChannel = 32;

// What a private copy of one of the user's transitions is made from.
struct TransitionTemplate {
	std::string id;
	std::string settingsJson;

	bool operator==(const TransitionTemplate &) const = default;
};

// UI thread only.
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

// Called on the UI thread.
class AirListener {
public:
	AirListener() = default;
	virtual ~AirListener() = default;

	AirListener(const AirListener &) = delete;
	AirListener &operator=(const AirListener &) = delete;
	AirListener(AirListener &&) = delete;
	AirListener &operator=(AirListener &&) = delete;

	virtual void partEnded() = 0;
	// The way back finished, or another source took the channel. show() can find that
	// too, so this may come from inside that call.
	virtual void wentOffAir() = 0;
};

// Puts the parts of a replay on air over the program, on a channel of its own, without
// touching the user's scenes. The transitions are private copies of the user's, made
// ahead of the first use because they read their settings on a later tick and open their
// own video on a thread. Everything runs on the UI thread except the signals, the tick
// and what follows the pass, which only note what they saw for the UI thread to act on.
class AirComposition {
public:
	// All three outlive the composition.
	AirComposition(obs_source_t *replay, ReplayStore &store, AirListener &listener);
	~AirComposition();

	AirComposition(const AirComposition &) = delete;
	AirComposition &operator=(const AirComposition &) = delete;
	AirComposition(AirComposition &&) = delete;
	AirComposition &operator=(AirComposition &&) = delete;

	// Null, or one that outlives the composition. OBS's fade stands in for a
	// transition it does not have.
	void setCatalog(const TransitionCatalog *catalog) noexcept { catalog_ = catalog; }
	std::vector<std::string> transitionNames() const;
	// A transition's length applies the next time it is used; the rest once nothing
	// is on air.
	void setSettings(const AirSettings &settings);
	// Before a replay starts: remakes a transition edited in OBS, and looks again for
	// an intro or outro whose file was missing, for the next replay, as this one does
	// not wait for the disk. Blocks for a moment only when a transition was just made
	// and is not ready.
	void prepare();
	// Makes the intro and outro whose files the store found since, once nothing is on
	// air.
	void takeLooks() { applyMedia(false); }
	bool hasIntro() const noexcept { return intro_.source != nullptr; }
	bool hasOutro() const noexcept { return outro_.source != nullptr; }
	// The file the settings ask for that was not found or could not be made into a
	// source; empty when there is none or the store has not looked yet.
	std::string missingIntro() const;
	std::string missingOutro() const;
	// The file of a video that had its time on air and showed nothing. An image
	// source does not say whether it could read its file.
	std::string unplayableIntro() const;
	std::string unplayableOutro() const;
	// True also while the composition holds it.
	bool channelFree() const;

	// Never Live, and an intro or outro only if there is one. When another source
	// took the channel the composition goes off air instead.
	void show(AirPhase part);
	// The listener hears wentOffAir() when it is over. False when there is no way
	// back to wait for, as nothing is on air any more.
	bool leave();
	// At once, and the listener hears nothing. closing says that no replay follows.
	void cut(bool closing = false);
	// For good, before libobs shuts down, as the sources it made belong to other
	// modules.
	void destroy();

	bool onAir() const noexcept { return onChannel_ != nullptr; }
	bool leaving() const noexcept { return leaving_; }
	// Live once the way back started.
	AirPhase shown() const noexcept { return shown_; }
	// Null for Live and for a part there is nothing to show for.
	obs_source_t *partSource(AirPhase part) const noexcept;

private:
	struct Media {
		const char *name = nullptr;
		obs_source_t *source = nullptr;
		AirMedia made{};
		// Null once what the store found is taken.
		std::shared_ptr<const StoreRead> look{};
		bool missing = false;
		bool unplayable = false;
		// It had its time on air with its file open, and no picture came of it.
		bool pictureless = false;
		// Written by the source's signal.
		std::atomic<bool> ended{false};
	};

	struct Task {
		std::weak_ptr<int> alive;
		AirComposition *composition = nullptr;
		uint64_t watch = 0;
		bool lost = false;
		bool probe = false;
		bool ended = false;
	};

	// Left null when no transition can be made. Never the one on the channel.
	void makeTransition(obs_source_t *&transition, TransitionTemplate &made, const AirTransition &wanted,
			    const char *name);
	TransitionTemplate pick(const std::string &name) const;
	void releaseTransition(obs_source_t *&transition);
	void applyTransitions();
	bool transitionReady(obs_source_t *transition) const;
	void awaitTransitions();
	// With again, the store looks once more for a file that was missing or could not
	// be played.
	void updateMedia(Media &media, const AirMedia &wanted, bool again);
	void makeMedia(Media &media);
	void releaseMedia(Media &media);
	void applyMedia(bool again);
	void remakeUnplayable(Media &media);
	// The intro or outro on air, or null when that is not a video.
	Media *videoOnAir() noexcept;
	void judgeVideo();
	bool holdsChannel() const;
	// Takes the composition off air when true. Checked before each write, so that the
	// tick that would tell is not waited for. libobs cannot write a channel only if
	// it is unchanged, so a source that takes it right after this is still
	// overwritten.
	bool channelLost();
	void takeChannel(obs_source_t *source);
	// Ends a run the transition was on as running out would, so a watch still on it
	// sees the stop.
	void endTransition(obs_source_t *transition, obs_source_t *showing);
	// Makes whatever the last watch saw stale, and watches for the end of the media,
	// the stop of the transition or the deadline, whichever comes first; zero for no
	// deadline. Every way for a part to leave the air comes through here first.
	void watch(obs_source_t *media, obs_source_t *transition, uint64_t deadline);
	void offAir(bool emptyChannel, bool closing = false);

	// Gives the UI thread what the tick saw, once the pass that follows the tick is
	// drawn. A transition places what it shows as it ticks, so a part it is set to
	// between a tick and its pass is drawn by that pass where the part before was, or
	// not at all. Told right after a pass, the UI thread has the time until the next
	// tick to cut.
	void handOver() noexcept;
	void onTask(const Task &task);
	void probeDuration();

	static void handleTick(void *data, float seconds) noexcept;
	static void handleRendered(void *data) noexcept;
	static void runTask(void *param) noexcept;
	static void handleChannelChange(void *data, calldata_t *call) noexcept;
	static void handleMediaStarted(void *data, calldata_t *call) noexcept;
	static void handleMediaEnded(void *data, calldata_t *call) noexcept;
	static void noteMediaEnded(void *data, calldata_t *call) noexcept;
	static void handleTransitionStop(void *data, calldata_t *call) noexcept;

	obs_source_t *replay_ = nullptr;
	ReplayStore &store_;
	AirListener &listener_;
	const TransitionCatalog *catalog_ = nullptr;
	AirSettings settings_;
	bool destroyed_ = false;

	// UI thread only.
	obs_source_t *in_ = nullptr;
	obs_source_t *out_ = nullptr;
	TransitionTemplate inMade_;
	TransitionTemplate outMade_;
	Media intro_{.name = "Tapeloop intro"};
	Media outro_{.name = "Tapeloop outro"};
	obs_source_t *onChannel_ = nullptr;
	AirPhase shown_ = AirPhase::Live;
	bool leaving_ = false;
	// libobs may not have seen what went off air go inactive before this tick.
	uint64_t goneSeenAtTick_ = 0;
	// A transition was made and has not been waited for yet.
	bool settling_ = false;
	uint64_t madeAtTick_ = 0;

	// Shared by the signals, the tick and the UI thread, which alone changes watch_.
	// No libobs call is made while it is held: the channel signal comes with libobs's
	// channel lock held.
	std::mutex mutex_;
	uint64_t watch_ = 0;
	obs_source_t *watchedMedia_ = nullptr;
	bool started_ = false;
	uint64_t startedAt_ = 0;
	bool probe_ = false;
	bool ended_ = false;
	obs_source_t *watchedTransition_ = nullptr;
	bool stopped_ = false;
	// os_gettime_ns() time; zero for none.
	uint64_t deadline_ = 0;
	// The deadline asks the video its length again rather than ending it.
	bool reprobe_ = false;
	obs_source_t *expected_ = nullptr;
	bool onAir_ = false;
	bool lost_ = false;
	// So that the tick looks only while the composition is on the channel. Relaxed is
	// enough: the flag only gates a look at what mutex_ orders, and a stale value
	// costs a tick's delay, or a look that finds nothing to do.
	std::atomic<bool> armed_{false};
	std::atomic<uint64_t> ticks_{0};
	// Graphics thread only: what handOver() gives next.
	std::unique_ptr<Task> seen_;

	std::shared_ptr<int> alive_ = std::make_shared<int>(0);
};

} // namespace tapeloop::obs
