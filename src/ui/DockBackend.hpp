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

class QWidget;

namespace tapeloop::ui {

class OverlayView;

// Waiting: the source has no picture yet, as display, window and game captures do until
// something shows them. WaitingForVideoMemory is tried again on its own; NoVideoMemory was,
// and now needs the user. TooLarge starts once the source is smaller.
enum class SourceState { Stopped, Waiting, WaitingForVideoMemory, NoVideoMemory, TooLarge, Running, Failed };

// A video source of the current scene collection, or one that only the current replay
// has, as the dock lists it.
struct DockSource {
	// For a missing source, the key and name in the replay's file: both can be any bytes,
	// and the name is empty when it has none.
	std::string uuid;
	std::string name;
	bool selected = false;
	SourceState state = SourceState::Stopped;
	Nanoseconds buffered{0};
	uint64_t bytes = 0;
	// Not kept active off air although the settings ask: it restarts when it becomes
	// active.
	bool activationLeftOut = false;
	// How its running encoder takes the frames; anything but Texture gets a note, which
	// for Readback says why.
	EncoderPath encoderPath = EncoderPath::Texture;
	ReadbackReason readbackReason = ReadbackReason::None;
	// Its running encoder is the one chosen in the advanced settings, which explains a
	// path that is not the optimal one.
	bool chosenEncoder = false;
	// The encoder chosen in the advanced settings could not start for it, or is not
	// available, and the automatic order went on.
	bool choiceSkipped = false;
	// Its HEVC encoder failed while it ran, and it uses H.264 from its next start.
	bool hevcFailed = false;
	// It holds less than its length, as the buffers together need more memory than they
	// may use.
	bool budgetLimited = false;
	// It runs with so little video memory left that OBS may stutter.
	bool lowVideoMemory = false;
	// It plays in the replay, in list order.
	bool shown = true;
	// Frames OBS gave its running encoder, and those skipped because the encoder had not
	// taken the ones before.
	uint64_t totalFrames = 0;
	uint64_t skippedFrames = 0;
	// The current replay has it and OBS does not: only its place and Shown can change, and
	// what is said above of capturing it does not apply.
	bool missing = false;
};

struct OverlaySource {
	std::string uuid;
	std::string name;
	bool scene = false;
	// Zero while it has no size yet.
	uint32_t width = 0;
	uint32_t height = 0;
	// Hidden and nested ones too. Replays leave such an overlay out, as it could draw them
	// twice.
	bool hasReplayView = false;
};

// A replay as the dock lists it.
struct DockReplay {
	uint64_t id = 0;
	std::chrono::system_clock::time_point capturedAt;
	size_t sources = 0;
	std::vector<std::string> tags;
	// The broadcast it belongs to; the dock groups replays under it.
	std::string broadcast;
	ReplayState state = ReplayState::Stored;
	// The name of its file without the extension, which is all a damaged replay has to
	// show.
	std::string fileName;
};

// An export as the dock shows it.
struct DockExport {
	enum class State { Waiting, Running, Done, Failed };

	uint64_t replay = 0;
	ExportFormat format = ExportFormat::Mp4;
	State state = State::Waiting;
	// The name of the replay's file without the extension.
	std::string name;
	// From 0 to 1 while it runs.
	double progress = 0.0;
	// Where its files went, once done.
	std::string folder;
	std::string error;
};

// An encoder a user may choose for replays.
struct EncoderChoice {
	std::string id;
	// As OBS names it.
	std::string name;
};

// The controls of the replay player, as its hotkeys have them.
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

// What the player the controls act on holds: the replay on air, or the replay cued before
// it goes on air.
struct DockPlayer {
	bool loaded = false;
	bool onAir = false;
	bool playing = false;
	// Thousandths of real time; negative plays backwards.
	int32_t rate = 1000;
	// From the clip's first frame.
	Nanoseconds position{0};
	Nanoseconds length{0};
	// A number that changes with the clip the player holds.
	uint64_t clip = 0;
	// Why the replay drawn last was decoded in memory, kept while none is loaded.
	DecodeFallback fallback = DecodeFallback::None;
};

// What the dock reads and changes. The plugin implements it on top of the capture
// manager; tests replace it, so the widgets run without OBS.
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
	// Both act at once, on the replay playing too. False when refused.
	virtual bool setShown(const std::string &uuid, bool shown) = 0;
	// Moves a source to the place of `target` in sources(), which moves one place toward
	// where the source was. Both are UUIDs, as the list the dock shows may be older than
	// sources().
	virtual bool moveSource(const std::string &uuid, const std::string &target) = 0;
	virtual BufferSettings settings() const = 0;
	virtual void setSettings(const BufferSettings &settings) = 0;
	// Another number once the scene collection is cleared, so that what was read from one
	// collection is not written into the next.
	virtual uint64_t collectionId() const = 0;
	// Rises when OBS went to another scene collection, once settings() are its own: two
	// collections may have the same settings.
	virtual uint64_t collectionsOpened() const = 0;
	virtual std::vector<EncoderChoice> encoderChoices() const = 0;
	// The names of the transitions the user has in OBS, in no particular order.
	virtual std::vector<std::string> transitions() const = 0;
	// The computer's memory in bytes, zero when it cannot be read.
	virtual uint64_t physicalMemory() const = 0;
	// What the selected sources need for their buffer lengths at their bitrates, and what
	// the buffers may use together.
	virtual uint64_t memoryNeeded() const = 0;
	virtual uint64_t memoryBudget() const = 0;
	// The video memory of the textures kept for overlays below full opacity, those of the
	// open overlay editor included.
	virtual uint64_t overlayVideoMemory() const = 0;
	// Whether replays waiting to be written were dropped since OBS started, as the disk
	// fell behind.
	virtual bool writesDropped() const = 0;
	// Whether the current replay leaves the buffers less than the memory set for them.
	virtual bool replayTakesMemory() const = 0;
	// The sizes the memory for decoded frames may be set to on this computer.
	virtual DecodedCacheBounds decodedCacheBounds() const = 0;

	virtual bool running() const = 0;
	virtual bool manualControlEnabled() const = 0;
	// Starts the buffers when they are stopped and stops them when they run. False when
	// refused.
	virtual bool toggleRunning() = 0;

	// Keeps what every buffer holds as a replay; zero when there was nothing to keep.
	virtual uint64_t captureReplay() = 0;
	// Newest first, the replays of a broadcast together; with a tag, only the replays
	// that carry it.
	virtual std::vector<DockReplay> replays(const std::string &tag = {}) const = 0;
	// Every tag, sorted.
	virtual std::vector<std::string> replayTags() const = 0;
	// Creates the tag if it is new. False when the replay is gone or the name not valid.
	virtual bool tagReplay(uint64_t id, const std::string &tag) = 0;
	// False when the replay is gone or does not carry the tag.
	virtual bool untagReplay(uint64_t id, const std::string &tag) = 0;
	// Takes the tag off every replay that carries it and forgets it. False when there is
	// no such tag.
	virtual bool deleteTag(const std::string &tag) = 0;
	// The replay that goes on air next; zero when there is none.
	virtual uint64_t currentReplay() const = 0;
	// The replay captured last, from the dock or by the hotkey; zero before the first.
	virtual uint64_t lastCapture() const = 0;
	virtual void pickReplay(uint64_t id) = 0;
	// Why the last try to put a replay on air did not go through.
	virtual AirRefusal airRefusal() const = 0;
	// The file of an intro or outro the settings ask for and replays go on air without,
	// empty when there is none.
	virtual std::string missingIntro() const = 0;
	virtual std::string missingOutro() const = 0;
	// The file of an intro or outro that showed nothing the last time it had its time on
	// air, empty when there is none.
	virtual std::string unplayableIntro() const = 0;
	virtual std::string unplayableOutro() const = 0;
	// The user's scenes the scene mode can show, in the order of OBS's scene list.
	virtual std::vector<OverlayScene> scenes() const = 0;
	// Whether a Tapeloop replay view shows in the scene or in what is nested in it. A
	// hidden one does not count. False when OBS does not have the scene.
	virtual bool sceneShowsReplay(const std::string &uuid) const = 0;
	// The name of the scene the scene mode asks for and replays go on air without, empty
	// when there is none.
	virtual std::string missingScene() const = 0;
	// The name of the scene the scene mode asks for when OBS has it and no replay view
	// shows in it, so that replays do not either. Empty otherwise.
	virtual std::string sceneWithoutReplay() const = 0;
	// The inputs and scenes with video, by name regardless of case. An overlay can show
	// those without a replay view in them. Groups, private sources, Tapeloop's replay views
	// and inputs in none of the user's scenes are left out.
	virtual std::vector<OverlaySource> overlaySources() const = 0;
	// The size of OBS's canvas, which overlays are placed on.
	virtual CanvasSize canvas() const = 0;
	// Opens OBS's own properties of the source, whose changes apply wherever it is shown.
	// False when there is no such source.
	virtual bool openProperties(const std::string &uuid) = 0;
	// A new live picture for the overlay editor, owned by `parent`; null when there is
	// none to draw.
	virtual OverlayView *createOverlayView(QWidget *parent) = 0;

	virtual bool canExport(ExportFormat format) const = 0;
	// Exports a stored replay in the background. False when refused.
	virtual bool exportReplay(uint64_t id, ExportFormat format) = 0;
	// Oldest first.
	virtual std::vector<DockExport> exports() const = 0;

	// A new surface that draws what the replay player shows; null when there is no
	// player.
	virtual std::unique_ptr<PictureSurface> pictureSurface() = 0;
	virtual DockPlayer player() const = 0;
	// Acts as the hotkey of the control does, every control on its press but a scrub,
	// which the dock holds from its press to its release. The release lets go of the
	// dock's hold only: a scrub the keys hold goes on.
	virtual void controlPlayer(PlayerControl control, bool pressed) = 0;
	// From the first frame of the clip, which is the one player() gave. Does nothing once
	// the player was given another, even one player() does not tell of yet.
	virtual void seekPlayer(Nanoseconds position, uint64_t clip) = 0;

	// Writes a warning to the log, for a failure the dock has no place to show.
	virtual void log(const std::string &message) = 0;
};

} // namespace tapeloop::ui
