// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

#include "core/Playhead.hpp"

#include <obs.h>
#include <util/config-file.h>

#include <array>
#include <cstddef>
#include <functional>
#include <memory>

namespace tapeloop::obs {

class CaptureManager;
class ReplayPlayer;
class SequencePlayer;

enum class HotkeyAction {
	StartStopBuffers,
	CaptureReplay,
	PutOnAir,
	TakeOffAir,
	PlayPause,
	Reverse,
	NextFrame,
	PreviousFrame,
	Faster,
	Slower,
	NormalSpeed,
	ScrubForward,
	ScrubBackward,
	SkipSource,
	NewerReplay,
	OlderReplay
};

inline constexpr size_t kHotkeyActions = 16;

// Registered as the frontend's own, so that OBS's settings list them and write their
// bindings into the profile. The handler runs on a later pass of the UI thread, never
// while libobs is calling the hotkey, in the order of the presses. Only the scrub keys
// send their release. Created and destroyed on the UI thread.
class ReplayHotkeys {
public:
	using Handler = std::function<void(HotkeyAction action, bool pressed)>;
	ReplayHotkeys(Handler handler, const char *(*text)(const char *key));
	~ReplayHotkeys();

	ReplayHotkeys(const ReplayHotkeys &) = delete;
	ReplayHotkeys &operator=(const ReplayHotkeys &) = delete;
	ReplayHotkeys(ReplayHotkeys &&) = delete;
	ReplayHotkeys &operator=(ReplayHotkeys &&) = delete;

	void load(config_t *profile) noexcept;
	obs_hotkey_id id(HotkeyAction action) const noexcept;
	// The name the profile keeps its bindings under.
	static const char *name(HotkeyAction action) noexcept;
	static const char *textKey(HotkeyAction action) noexcept;

private:
	struct Task;
	struct Binding {
		ReplayHotkeys *owner = nullptr;
		HotkeyAction action = HotkeyAction::CaptureReplay;
		// The release of a scrub key, made with its press so that it is never
		// lost for want of memory. Only handle() touches it, under libobs's
		// hotkey lock.
		std::unique_ptr<Task> release;
	};

	static void handle(void *data, obs_hotkey_id id, obs_hotkey_t *hotkey, bool pressed) noexcept;
	static void toUiThread(void *param) noexcept;
	static void run(void *param) noexcept;

	Handler handler_;
	std::array<Binding, kHotkeyActions> bindings_;
	std::array<obs_hotkey_id, kHotkeyActions> ids_{};
	std::shared_ptr<int> alive_ = std::make_shared<int>(0);
};

// The controls of the player act on the replay on air, or off air on the one cued.
// Nothing while the sequence is closed. UI thread.
void runHotkey(HotkeyAction action, bool pressed, CaptureManager &manager, SequencePlayer &sequence);

// A release lets go of the holder's own hold only, as the Playhead's releaseScrub() says.
// Nothing while the sequence is closed. UI thread.
void runScrub(ScrubHolder holder, ScrubDirection direction, bool pressed, SequencePlayer &sequence) noexcept;

// The player of the replay on air, or of the one cued. Null when there is neither.
ReplayPlayer *controlledPlayer(const SequencePlayer &sequence) noexcept;

} // namespace tapeloop::obs
