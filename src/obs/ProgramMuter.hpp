// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

#include "core/MutePolicy.hpp"

#include <obs.hpp>

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace tapeloop::obs {

// Where the scene collection says what is muted here and to be given back: an array of objects
// with the "uuid" and the "name" of each source. It is not part of Tapeloop's settings, so
// that it is read even when those cannot be.
inline constexpr const char *kMutedKey = "tapeloop_muted";

struct HeldSource {
	// The UUID of the public source, also when only private copies of it are on the program.
	std::string original;
	std::string name;
	bool leftMuted = false;
};

// Mutes the program while a replay plays its own sound on airChannel, and gives it back, by
// the rules of ProgramMute. It hears every change of mute that OBS signals of the sources it
// has met, on whatever thread, and tells those not made here on a later pass of the UI thread,
// on poll(), or in the call that comes first. OBS's own mute hotkey does nothing on a source
// already muted, and signals nothing, so one pressed for a source held here is not heard.
//
// It keeps only weak references to sources. With one held, OBS closes when the scene
// collection changes, a source that the user deletes goes on running, and one whose addition
// is undone and redone comes back under another name. Everything here is for the UI thread.
//
// OBS saves a source muted here as muted, so the scene collection says which ones are to be
// given back, and what a crash or a close during a replay left muted is opened when the
// collection is loaded.
class ProgramMuter final : private ProgramSources {
public:
	// requestSave asks OBS to save the scene collection later. It can come to nothing, as
	// while OBS has saving off, since it is called on every poll() until a save comes.
	ProgramMuter(uint32_t airChannel, std::function<void()> requestSave);
	~ProgramMuter() override;

	ProgramMuter(const ProgramMuter &) = delete;
	ProgramMuter &operator=(const ProgramMuter &) = delete;
	ProgramMuter(ProgramMuter &&) = delete;
	ProgramMuter &operator=(ProgramMuter &&) = delete;

	// A replay with sound goes on air. What a lack of memory leaves unmuted, the next
	// poll() mutes.
	void start() noexcept;
	// Something may have gone live on the program.
	void walkAgain() noexcept;
	// Gives the program back. Every way off air calls it, so it can come more than once,
	// and with nothing muted.
	void restore() noexcept;
	// Walks the program again if a replay with sound is on air, and does nothing at any
	// other time. For what OBS says that can come with a source going live.
	void programChanged() noexcept;
	// Called every second or so. Between replays it only tells the changes that wait, reads
	// again what load() could not and asks for the save that takes the mutes made here out
	// of the collection's file. During one it also asks for the save after which the file no
	// longer names a source that the user took over, and mutes what no signal heard here tells
	// of, like a source given a track.
	void poll() noexcept;
	// Writes what is held muted and to be given back. OBS calls back to save after it has
	// written the sources, so the two go together.
	void save(obs_data_t *collection) noexcept;
	// Gives back what the collection says was muted here, once its sources are loaded. The
	// data is null for a collection without any. Out of memory nothing is given back, a
	// save writes the same again, and nothing is muted until a poll() has read it.
	void load(obs_data_t *collection) noexcept;
	// Stops listening to the sources of the scene collection and forgets it. It does not
	// give the program back, so a restore() comes first.
	void release() noexcept;
	// A change that waits to be told counts already. Looks nothing up in OBS, so as not to
	// wait for someone who is going through its sources. Can throw std::bad_alloc.
	std::vector<HeldSource> held() const;
	// Asks for a save too, since a crash is to leave the source muted as well.
	void leaveMuted(const std::string &original, bool leave) noexcept;

private:
	// The last change of a source that waits to be told. The numbers go up with every
	// change, whatever the source.
	struct Notice {
		bool muted = false;
		uint64_t number = 0;
	};
	struct Listener {
		ProgramMuter *muter = nullptr;
		// Which object of OBS it listens to: a source whose removal is undone is another
		// one with the same UUID. The connection keeps the address from being used again.
		signal_handler_t *signals = nullptr;
		OBSWeakSourceAutoRelease source;
		// What a private copy was made from, as far as is known.
		OBSWeakSourceAutoRelease original;
		std::string copyOf;
		// Under mutex_.
		std::optional<Notice> notice;
		// Goes first, since the handler uses the rest.
		OBSSignal connection;
	};
	struct ToldNotice {
		std::string uuid;
		Notice notice;
	};
	struct Pass;

	std::optional<SourceState> state(const std::string &uuid) noexcept override;
	void setMuted(const std::string &uuid, bool muted) noexcept override;

	bool readJournal() noexcept;
	void askForSave() noexcept;

	void hearProgram() noexcept;
	void hearOtherCanvases() noexcept;
	void stopHearingProgram() noexcept;
	std::vector<WalkedSource> walk() noexcept;
	std::vector<WalkedSource> listenAndLook(const std::vector<OBSSourceAutoRelease> &sources);
	void listenTo(obs_source_t *source);
	bool staysHeld(const Listener &listener, const obs_source_t *source) const noexcept;
	void dropListenersOfGone() noexcept;
	void tellNotices() noexcept;
	std::optional<ToldNotice> takeNotice(uint64_t upTo);
	void logChanges() noexcept;

	static void muteChanged(void *param, calldata_t *data) noexcept;
	static void channelChanged(void *param, calldata_t *data) noexcept;
	static void canvasChanged(void *param, calldata_t *data) noexcept;
	static void sourceActivated(void *param, calldata_t *data) noexcept;
	static void transitionStarted(void *param, calldata_t *data) noexcept;
	void askForWalk() noexcept;
	void askForPass() noexcept;
	static void toUiThread(void *param) noexcept;
	static void runPass(void *param) noexcept;

	ProgramMute policy_;
	const uint32_t airChannel_;
	const std::function<void()> requestSave_;
	bool onAir_ = false;
	// What the collection's file says was muted, until the policy has it.
	OBSDataArrayAutoRelease unread_;
	// The UUIDs in the journal of the last save, to tell when it names one that is no longer
	// held.
	std::vector<std::string> journaled_;
	// The file has mutes that were given back, or a journal that is not the one of now.
	bool saveNeeded_ = false;
	// By UUID.
	std::map<std::string, Listener> listeners_;
	// The names of what was muted and unmuted here since the last line in the log.
	std::string mutedNames_;
	std::string unmutedNames_;

	// Connected while the replay is on air: to every channel, to every public source that goes
	// live, and to the transition on the program's channel, which OBS changes for one of the
	// scene's own. As with the sources, no reference is kept.
	bool hearsProgram_ = false;
	OBSSignal channels_;
	OBSSignal activations_;
	OBSSignal newCanvases_;
	// The channels of each canvas in the program but the main one, by its signals.
	std::map<signal_handler_t *, OBSSignal> canvases_;
	signal_handler_t *transitionSignals_ = nullptr;
	OBSSignal transition_;

	// Held only to write or take a notice. libobs calls the handler with the lock of the
	// signal held, which connecting and disconnecting wait for.
	mutable std::mutex mutex_;
	uint64_t lastNotice_ = 0;
	bool passAsked_ = false;

	std::shared_ptr<int> alive_ = std::make_shared<int>(0);
};

} // namespace tapeloop::obs
