// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

#include "core/BufferSettings.hpp"
#include "core/DecodeFallback.hpp"
#include "core/EncoderPolicy.hpp"
#include "core/ReplayExport.hpp"
#include "core/ReplayPlayerState.hpp"
#include "core/ReplayState.hpp"
#include "ui/PictureSurface.hpp"

#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace tapeloop::ui {

// Waiting: the source has no picture yet, as display, window and game captures do until
// something shows them. WaitingForVideoMemory is tried again on its own; NoVideoMemory
// needs the user.
enum class SourceState { Stopped, Waiting, WaitingForVideoMemory, NoVideoMemory, TooLarge, Running, Failed };

// Of the current scene collection, or only in the current replay.
struct DockSource {
	// For a missing source, as in the replay's file: both can be any bytes, and the
	// name may be empty.
	std::string uuid;
	std::string name;
	bool selected = false;
	SourceState state = SourceState::Stopped;
	Nanoseconds buffered{0};
	uint64_t bytes = 0;
	// It restarts when it becomes active, so it is not kept active off air although
	// the settings ask.
	bool activationLeftOut = false;
	// Of the encoder running. Anything but Texture gets a note.
	EncoderPath encoderPath = EncoderPath::Texture;
	ReadbackReason readbackReason = ReadbackReason::None;
	// The encoder running is the one chosen in the advanced settings.
	bool chosenEncoder = false;
	// The encoder chosen could not start for it, or is not available, and the
	// automatic order went on.
	bool choiceSkipped = false;
	// It uses H.264 from its next start.
	bool hevcFailed = false;
	// It holds less than its length, for the memory budget.
	bool budgetLimited = false;
	// It runs, but OBS may stutter for lack of video memory.
	bool lowVideoMemory = false;
	// It plays in the replay.
	bool shown = true;
	// The current replay has it and OBS does not: only its place and Shown can
	// change.
	bool missing = false;
};

struct DockReplay {
	uint64_t id = 0;
	std::chrono::system_clock::time_point capturedAt;
	size_t sources = 0;
	std::vector<std::string> tags;
	std::string broadcast;
	ReplayState state = ReplayState::Stored;
	// Without the extension. All a damaged replay has to show.
	std::string fileName;
};

struct DockExport {
	enum class State { Waiting, Running, Done, Failed };

	uint64_t replay = 0;
	ExportFormat format = ExportFormat::Mp4;
	State state = State::Waiting;
	// The replay's file, without the extension.
	std::string name;
	// From 0 to 1.
	double progress = 0.0;
	std::string folder;
	std::string error;
};

struct EncoderChoice {
	std::string id;
	std::string name;
};

enum class PlayerControl {
	PlayPause,
	Reverse,
	PreviousFrame,
	NextFrame,
	Slower,
	Faster,
	NormalSpeed,
	ScrubBackward,
	ScrubForward,
};

// The replay on air, or the one cued.
struct DockPlayer {
	bool loaded = false;
	bool onAir = false;
	bool playing = false;
	// Thousandths of real time; negative plays backwards.
	int32_t rate = 1000;
	// From the clip's first frame.
	Nanoseconds position{0};
	Nanoseconds length{0};
	// Changes with the clip the player holds.
	uint64_t clip = 0;
	// Of the replay drawn last, kept while none is loaded.
	DecodeFallback fallback = DecodeFallback::None;
};

// Implemented on top of the capture manager; tests replace it, so the widgets run without
// OBS.
class DockBackend {
public:
	DockBackend() = default;
	virtual ~DockBackend() = default;

	DockBackend(const DockBackend &) = delete;
	DockBackend &operator=(const DockBackend &) = delete;
	DockBackend(DockBackend &&) = delete;
	DockBackend &operator=(DockBackend &&) = delete;

	// In the order a replay shows them.
	virtual std::vector<DockSource> sources() const = 0;
	// Both act on the replay playing too. False when refused.
	virtual bool setShown(const std::string &uuid, bool shown) = 0;
	// To the place of `target` in sources(). Both are UUIDs, as the list the dock
	// shows may be older than sources().
	virtual bool moveSource(const std::string &uuid, const std::string &target) = 0;
	virtual BufferSettings settings() const = 0;
	virtual void setSettings(const BufferSettings &settings) = 0;
	// Rises when OBS went to another scene collection, once settings() are its own:
	// two collections may have the same settings.
	virtual uint64_t collectionsOpened() const = 0;
	virtual std::vector<EncoderChoice> encoderChoices() const = 0;
	// In no particular order.
	virtual std::vector<std::string> transitions() const = 0;
	// In bytes, zero when it cannot be read.
	virtual uint64_t physicalMemory() const = 0;
	// What the buffers need at their bitrates, and what they may use together.
	virtual uint64_t memoryNeeded() const = 0;
	virtual uint64_t memoryBudget() const = 0;
	// Since OBS started, as the disk fell behind.
	virtual bool writesDropped() const = 0;
	// The current replay leaves the buffers less than the memory set for them.
	virtual bool replayTakesMemory() const = 0;
	virtual DecodedCacheBounds decodedCacheBounds() const = 0;

	virtual bool running() const = 0;
	virtual bool manualControlEnabled() const = 0;
	// False when refused.
	virtual bool toggleRunning() = 0;

	// Zero when there was nothing to keep.
	virtual uint64_t captureReplay() = 0;
	// Newest first, the replays of a broadcast together. An empty tag gives them all.
	virtual std::vector<DockReplay> replays(const std::string &tag = {}) const = 0;
	// Sorted.
	virtual std::vector<std::string> replayTags() const = 0;
	// Creates the tag if it is new. False when the replay is gone or the name not
	// valid.
	virtual bool tagReplay(uint64_t id, const std::string &tag) = 0;
	virtual bool untagReplay(uint64_t id, const std::string &tag) = 0;
	virtual bool deleteTag(const std::string &tag) = 0;
	// The replay that goes on air next; zero when there is none.
	virtual uint64_t currentReplay() const = 0;
	// From the dock or by the hotkey; zero before the first.
	virtual uint64_t lastCapture() const = 0;
	virtual void pickReplay(uint64_t id) = 0;
	virtual AirRefusal airRefusal() const = 0;
	// The file the settings ask for and replays go on air without; empty when there
	// is none.
	virtual std::string missingIntro() const = 0;
	virtual std::string missingOutro() const = 0;
	// The file of one that showed nothing the last time it had its time on air.
	virtual std::string unplayableIntro() const = 0;
	virtual std::string unplayableOutro() const = 0;

	virtual bool canExport(ExportFormat format) const = 0;
	// In the background. False when refused.
	virtual bool exportReplay(uint64_t id, ExportFormat format) = 0;
	// Oldest first.
	virtual std::vector<DockExport> exports() const = 0;

	// Null when there is no player.
	virtual std::unique_ptr<PictureSurface> pictureSurface() = 0;
	virtual DockPlayer player() const = 0;
	// As the hotkey of the control. A scrub is held from its press to its release,
	// which lets go of the dock's hold only.
	virtual void controlPlayer(PlayerControl control, bool pressed) = 0;
	// position is from the first frame of the clip, and clip is the one player()
	// gave. Does nothing once the player was given another, even one player() does
	// not tell of yet.
	virtual void seekPlayer(Nanoseconds position, uint64_t clip) = 0;

	// For a failure the dock has no place to show.
	virtual void log(const std::string &message) = 0;
};

} // namespace tapeloop::ui
