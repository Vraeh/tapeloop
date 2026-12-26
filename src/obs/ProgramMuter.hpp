// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

#include "core/MutePolicy.hpp"

#include <obs.hpp>

#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace tapeloop::obs {

// Mutes the program while a replay plays its own sound on airChannel, and gives it back, by
// the rules of ProgramMute. It hears every change of mute of the sources it has met, on
// whatever thread OBS signals it, and tells those not made here on a later pass of the UI
// thread, on poll(), or in the call that comes first.
//
// It keeps no reference to a source: OBS closes if one is held when the scene collection
// changes, and a removal that is undone while one is held brings the source back under
// another UUID. Everything here is for the UI thread.
class ProgramMuter final : private ProgramSources {
public:
	explicit ProgramMuter(uint32_t airChannel);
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
	// and with nothing muted. True while the collection's file has mutes made here in it,
	// which takes a save to undo.
	bool restore() noexcept;
	// Called every second or so. Between replays it only tells the changes that wait.
	void poll() noexcept;
	// Stops listening to the sources of the scene collection and forgets it. It does not
	// give the program back, so a restore() comes first.
	void release() noexcept;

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

	std::vector<WalkedSource> walk() noexcept;
	void listenTo(obs_source_t *source);
	void dropListenersOfGone() noexcept;
	void tellNotices() noexcept;
	std::optional<ToldNotice> takeNotice(uint64_t upTo);
	void logChanges() noexcept;

	static void muteChanged(void *param, calldata_t *data) noexcept;
	void askForPass() noexcept;
	static void toUiThread(void *param) noexcept;
	static void runPass(void *param) noexcept;

	ProgramMute policy_;
	const uint32_t airChannel_;
	bool onAir_ = false;
	// By UUID.
	std::map<std::string, Listener> listeners_;
	// The names of what was muted and unmuted here since the last line in the log.
	std::string mutedNames_;
	std::string unmutedNames_;

	// Held only to write or take a notice. libobs calls the handler with the lock of the
	// signal held, which connecting and disconnecting wait for.
	std::mutex mutex_;
	uint64_t lastNotice_ = 0;
	bool passAsked_ = false;

	std::shared_ptr<int> alive_ = std::make_shared<int>(0);
};

} // namespace tapeloop::obs
