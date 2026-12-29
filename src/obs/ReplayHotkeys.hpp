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
	PutOnAirWithAudio,
	TakeOffAir,
	ToggleReplayAudio,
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

inline constexpr size_t kHotkeyActions = 18;

// Tapeloop's hotkeys, registered as the frontend's own, so that OBS's settings list them
// and write their bindings into the profile. Every press, and the release of a scrub,
// goes to the handler on a later pass of the UI thread, never while libobs is calling the
// hotkey, in the order they came, unless the hotkeys are gone by then. A scrub key's
// press goes only with room for its release. Created and destroyed on the UI thread.
class ReplayHotkeys {
public:
	using Handler = std::function<void(HotkeyAction action, bool pressed)>;
	// text gives the description of a locale key.
	ReplayHotkeys(Handler handler, const char *(*text)(const char *key));
	~ReplayHotkeys();

	ReplayHotkeys(const ReplayHotkeys &) = delete;
	ReplayHotkeys &operator=(const ReplayHotkeys &) = delete;
	ReplayHotkeys(ReplayHotkeys &&) = delete;
	ReplayHotkeys &operator=(ReplayHotkeys &&) = delete;

	// The bindings the profile holds for each.
	void load(config_t *profile) noexcept;
	obs_hotkey_id id(HotkeyAction action) const noexcept;
	// The name the profile keeps its bindings under, and the locale key of its description.
	static const char *name(HotkeyAction action) noexcept;
	static const char *textKey(HotkeyAction action) noexcept;

private:
	struct Task;
	struct Binding {
		ReplayHotkeys *owner = nullptr;
		HotkeyAction action = HotkeyAction::CaptureReplay;
		// The release of a scrub key, made with its press so that the release is never
		// lost for want of memory. Only handle() touches it, under libobs's hotkey lock.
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

// What each hotkey does: the buffers and the replay list through the manager, the replay
// on air through the sequence. The controls of the player act while a source is on air,
// and off air on the replay cued. Newer and older move the replay that goes on air next
// through every replay that is not damaged, newest first, and the cue with it, as does a
// capture. The scrub keys hold a scrub as runScrub() does. None of them does anything
// while the sequence is closed. UI thread.
void runHotkey(HotkeyAction action, bool pressed, CaptureManager &manager, SequencePlayer &sequence);

// A press holds a scrub one way for the holder, on the player the controls act on, and
// its release lets go of that hold only: the scrub goes on while another input holds it,
// as the Playhead's holdScrub() says. Nothing while the sequence is closed. UI thread.
void runScrub(ScrubHolder holder, ScrubDirection direction, bool pressed, SequencePlayer &sequence) noexcept;

// The player the controls act on: the one on air, or the one holding the cued replay.
// Null when there is neither.
ReplayPlayer *controlledPlayer(const SequencePlayer &sequence) noexcept;

} // namespace tapeloop::obs
