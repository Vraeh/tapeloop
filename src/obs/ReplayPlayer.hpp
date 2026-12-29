// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

#include "core/AudioDecoder.hpp"
#include "core/AudioFiller.hpp"
#include "core/AudioTimeline.hpp"
#include "core/AudioWindow.hpp"
#include "core/DecodeFallback.hpp"
#include "core/DecodePlanner.hpp"
#include "core/FailurePacer.hpp"
#include "core/GopSource.hpp"
#include "core/MediaTime.hpp"
#include "core/Playhead.hpp"
#include "decode/Picture.hpp"
#include "decode/PictureDecoder.hpp"
#include "obs/GpuPictures.hpp"
#include "obs/PictureRenderer.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <vector>

namespace tapeloop::obs {

// The speeds faster() and slower() move between, in thousandths of real time.
inline constexpr std::array<int32_t, 5> kSpeedPresets{250, 500, 750, 1000, 2000};

// What render() draws from the tick that takes a clip in until the first picture of that
// clip is ready.
enum class UntilReady {
	DrawNothing,
	// The picture that was on screen, of whatever clip before.
	HoldPicture
};

// How long the audio that is due may be missing on end before it counts as audio that cannot be
// played. A disk that is only slow gives it sooner.
inline constexpr Nanoseconds kMissingAudioTime = std::chrono::seconds{2};

// What a player shows, for the source, the dock and tests.
struct PlayerState {
	bool loaded = false;
	bool playing = false;
	bool scrubbing = false;
	// Thousandths of real time; negative plays backwards.
	int32_t rate = 1000;
	Nanoseconds position{0};
	// The times of the clip's first and last frames, where seek() stops.
	Nanoseconds start{0};
	Nanoseconds end{0};
	// The frame the playhead is on, and the frame the last render() drew, as indexes into
	// the clip's frames in time order. Nothing is drawn of a clip before its first frame
	// is decoded, and a picture held from another clip is none of its frames.
	size_t frame = 0;
	std::optional<size_t> drawn;
	size_t frames = 0;
	// The size of the picture last drawn, of whatever clip, or before the first ever of the
	// one that waits to be: whoever places the source reads it ahead of the render() that
	// draws that one.
	uint32_t width = 0;
	uint32_t height = 0;
	// Why the picture last drawn was decoded in memory. A load does not clear it, so it
	// changes only once a picture comes another way.
	DecodeFallback fallback = DecodeFallback::None;
	// The number load() gave the clip the playhead holds, zero before the first.
	uint64_t clip = 0;
	// The clip played forward to its last frame and stopped there, and nothing moved it
	// since. Reaching the first frame backwards, or the last one by stepping, scrubbing
	// or seeking, is not an end: whoever did it is still at the controls.
	bool ended = false;
};

// The memory of the machine a player keeps decoded frames in, which bounds how much of it
// they may take.
struct PlayerMemory {
	// A system size nobody could read leaves room for the default cache and no more.
	MemorySizes sizes{0, uint64_t{4} * kDefaultDecodedCacheBytes};
	// Where the frames of the pictures on the GPU are. Those of a picture in memory are in
	// system memory, even from a decoder asked for the GPU.
	FrameMemory onGpu = FrameMemory::System;
};

// The frame of video that a tick is for, and where its audio goes.
struct AudioOutput {
	// OBS's own, of the frame and between two of them.
	Nanoseconds videoTime{0};
	Nanoseconds interval{0};
	// Called inside tick() with the audio locked, so it must not wait for the decoding thread,
	// nor call the player.
	AudioSink *sink = nullptr;
};

// Plays one clip at a time. tick() moves the playhead by the elapsed time it is given,
// the decoder decodes the frame the playhead is on, and render() draws the last frame
// decoded for the current clip. Decoding runs on a thread of the player's own once
// start() is called, and never on the thread of tick() or render(), which in OBS is the
// graphics thread: a frame takes as long to decode as it takes, and the picture on
// screen follows when it is ready. Before start() the caller runs decodeNext() itself.
//
// Controls and load() may come from any thread and take effect at the next tick, in the
// order they were given. Calls to tick() do not overlap, nor do calls to render(), which
// run inside the graphics context. OBS makes both on its graphics thread, but whatever
// draws the source on a thread of its own, as a plugin taking a screenshot of it may,
// calls render() while the source ticks. They share nothing outside the lock: a render()
// that starts after the tick that takes a clip in draws nothing of the clip before, and
// one that was drawing then reports no frame drawn in state(). Once warm, playing,
// stepping and scrubbing allocate nothing on any of these threads, except what the
// planner needs for a GOP longer than any before it.
//
// A clip loaded with HoldPicture is the exception: the picture on screen stays there until
// the same render() that draws the first one of the new clip, or for good when none of
// them can be decoded. Meanwhile state() reports no frame drawn, and the size of the
// picture held. It goes with the next clip loaded without holding, and does not come back.
//
// Pictures in memory are copied into buffers of the player's own, which render() uploads
// into the caller's renderer. Pictures on the GPU are published into the GpuPictures the
// player was given and drawn from there; without one they are not shown, and the decoder
// is not asked for them. Whenever its generation changes, as after a device rebuild, the
// frame on screen is handed over again, since what was drawn from it is gone and textures
// in OBS may have lost what they held. It is prepared inside the graphics context, by
// render() or by the first tick() that finds pictures of another size waiting, which
// enters it for that alone and with no lock of the player held.
//
// When the GpuPictures cannot be prepared for the decoder's pictures, the player makes
// another decoder, asked for pictures in memory, which picks the clip up at the frame the
// playhead is on and decodes every clip after it. The GpuPictures is not prepared again,
// and the change is logged once.
//
// A frame that cannot be shown for a reason that may pass, because its GOP could not be
// read just then or memory ran out, is asked for again while the playhead stays on it,
// every kGopRetryInterval, or less often when a read takes long to fail, so that a paused
// replay shows it without anyone touching the controls. What cannot be read is logged at
// most once a minute, and what is damaged apart from what may still be read.
//
// A clip is silent, and nothing of its audio is read, until startAudio(). From then on the
// decoding side keeps about a second of it ready past the playhead, paused too, a piece at a
// time between two pictures, and tick() pushes it. Audio that is not ready is silent and holds
// no picture back.
class ReplayPlayer {
public:
	// Makes the decoder on the decoding thread, the first time a clip needs one, so
	// that whatever device it opens is not opened on the caller's thread. onGpu says
	// whether its pictures may stay on the GPU; false asks for pictures in memory. Null,
	// or an exception, leaves the clip without pictures, and the next load() tries again.
	using DecoderFactory = std::function<std::unique_ptr<decode::PictureDecoder>(bool onGpu)>;
	// The same for the first clip that plays audio. Null, or an exception, leaves the clip
	// without audio, except for std::bad_alloc: that is tried again while the clip is loaded.
	using AudioDecoderFactory = std::function<std::unique_ptr<AudioDecoder>()>;

	// The GpuPictures, if any, outlives the player, and is asked here for its refusal().
	// The clock says when to ask again for what could not be read, to the planner and to
	// the player's wait alike.
	explicit ReplayPlayer(DecoderFactory decoders, PlayerMemory memory = {}, GpuPictures *gpu = nullptr,
			      Nanoseconds (*clock)() noexcept = steadyTime, AudioDecoderFactory audioDecoders = {});
	// Calls stop(). The player holds nothing of the graphics context.
	~ReplayPlayer();

	ReplayPlayer(const ReplayPlayer &) = delete;
	ReplayPlayer &operator=(const ReplayPlayer &) = delete;
	ReplayPlayer(ReplayPlayer &&) = delete;
	ReplayPlayer &operator=(ReplayPlayer &&) = delete;

	// Starts the decoding thread, after which the caller no longer runs decodeNext().
	// False when the thread cannot be created, or after stop(). start() and stop() come
	// from the thread that owns the player.
	bool start() noexcept;
	// Waits for the frame or the piece of audio being decoded and ends the decoding thread,
	// which closes the decoders it opened. Nothing is decoded after it.
	void stop() noexcept;

	// Starts over with another clip, paused on its first frame at the speed the
	// previous one had. Null, or a clip with no frames, leaves nothing to show and holds
	// nothing. Returns the clip's number, which state() reports once a tick took the clip
	// in, or zero, with nothing changed, when memory for the clip's frame times runs out.
	uint64_t load(std::unique_ptr<GopSource> gops, UntilReady untilReady = UntilReady::DrawNothing) noexcept;

	// The memory decoded frames may take, in MiB, for every clip loaded from now on; the
	// one loaded last keeps what it had. Kept within cacheBounds(). From any thread, as
	// the two below.
	void setCacheSize(int64_t mib) noexcept;
	// The sizes this machine allows, by the memory the last picture decoded was in. Before
	// the first, a player with GpuPictures expects them on the GPU.
	DecodedCacheBounds cacheBounds() const noexcept;
	// What the clip the decoder took last may take, in bytes, with what its audio takes; zero
	// before the first.
	size_t cacheBytes() const noexcept { return cacheBytes_ + audioBytes(); }
	// The audio's part of it: zero until startAudio(), and again once a clip loads after
	// stopAudio().
	size_t audioBytes() const noexcept { return window_.bytes(); }
	// The number of the last clip found to have audio that cannot play: damaged or in a form that
	// cannot be decoded, which shows as it is read, usually about a second before the playhead
	// gets there; or missing for kMissingAudioTime while it should be heard, until some is read
	// again or the clip on screen has none. Zero without one. From any thread.
	uint64_t unplayableAudioClip() const noexcept
	{
		return std::max(unplayableAudioClip_.load(), missingAudioClip_.load());
	}

	void play() noexcept;
	void pause() noexcept;
	void togglePause() noexcept;
	// Thousandths of real time; negative plays backwards. Zero pauses.
	void setRate(int32_t rate) noexcept;
	// To the next speed of kSpeedPresets up or down, or to real time, keeping the
	// direction and the play state. From between two presets the next one is the
	// nearest that way; past the last one that way the speed stays.
	void faster() noexcept;
	void slower() noexcept;
	void normalSpeed() noexcept;
	void reverse() noexcept;
	// Pauses and moves by whole frames.
	void step(int frames) noexcept;
	void seek(Nanoseconds time) noexcept;
	// Measured from the first frame of the clip the seek applies to, so that one given
	// right after load() lands in the new clip, which state() reports only after a tick.
	// One given for a clip, by its number, is dropped when that is not the last one loaded.
	void seekFromStart(Nanoseconds offset, std::optional<uint64_t> clip = std::nullopt) noexcept;
	// As the Playhead's. The release of a hold is never dropped, however many controls
	// came before it.
	void holdScrub(ScrubHolder holder, ScrubDirection direction) noexcept;
	void releaseScrub(ScrubHolder holder, ScrubDirection direction) noexcept;

	// The audio of an airing, which is off until this. From any thread and at the next tick, as
	// the two below. Before play(), it gives the audio the time to be ready. The gain is
	// linear, and slowMotion plays the audio of slow motion too.
	void startAudio(float gain, bool slowMotion = false) noexcept;
	void setAudioGain(float gain) noexcept;
	// The next tick fades the audio out. The player has to be ticked until audioEnd() has
	// passed, or the end is cut.
	void stopAudio() noexcept;
	// When all that was pushed has played, on the clock of AudioOutput::videoTime. Null while
	// the audio is on, or its fade is yet to be pushed. In the past if nothing was pushed.
	// A tick without an output ends the wait for the fade: the next one that has an output
	// still pushes it, which makes this later.
	std::optional<Nanoseconds> audioEnd() const noexcept;
	// Before the first tick that is to play audio, and again only when OBS's audio is reset: it
	// forgets what was pushed. On the thread of tick(). False, with nothing changed, when
	// memory runs out.
	bool resetAudio(uint32_t outputRate) noexcept;

	// Not with a lock held that a thread inside the graphics context may wait for. Without
	// an output there is no audio.
	void tick(Nanoseconds elapsed, const AudioOutput *output = nullptr) noexcept;
	// Inside the graphics context. Draws the picture as large as fits width by height,
	// centered, at the origin of the current matrix, or at its own size when both are zero;
	// false when there is nothing to draw. Whoever draws has placed the source by the size
	// of the picture before, and one of another shape would be stretched to fill that. The
	// renderer is the same on every call.
	bool render(PictureRenderer &renderer, uint32_t width, uint32_t height) noexcept;
	// Decodes what changed since the last call, or the frame that is due to be asked for
	// again, and then a piece of audio if there is one to do. False when there was neither.
	bool decodeNext() noexcept;

	PlayerState state() const noexcept;
	// The rate once the next tick has applied the controls given so far, which state()
	// reports only after it.
	int32_t rateAhead() const noexcept;

private:
	enum class Control {
		Play,
		Pause,
		TogglePause,
		Rate,
		Faster,
		Slower,
		NormalSpeed,
		Reverse,
		Step,
		Seek,
		SeekFromStart,
		HoldScrub,
		ReleaseScrub
	};
	struct Command {
		Control control = Control::Play;
		int64_t value = 0;
	};
	// The frame the playhead is on, as the decoder is asked for it.
	struct Wanted {
		uint64_t clip = 0;
		size_t frame = 0;
		Nanoseconds time{0};
		PlayDirection direction = PlayDirection::Forward;
	};
	struct Shown {
		uint64_t clip = 0;
		size_t frame = 0;
		uint32_t width = 0;
		uint32_t height = 0;
		bool onGpu = false;
		DecodeFallback fallback = DecodeFallback::None;
	};
	struct Airing {
		bool withAudio = false;
		bool slowMotion = false;
		float gain = 0.0f;
	};
	// What the decoding side takes in one go. republish asks for the frame on screen
	// again, and inMemory for pictures in memory from now on.
	struct Request {
		bool forPictures = false;
		bool forAudio = false;
		bool withAudio = false;
		bool newClip = false;
		uint64_t clip = 0;
		std::unique_ptr<GopSource> gops;
		std::optional<Wanted> wanted;
		bool republish = false;
		bool inMemory = false;
		int64_t cacheMiB = 0;
	};
	// A picture in memory of the player's own: the decoding side fills one while
	// render() reads another, and the third holds the newest one ready. A picture on the
	// GPU went to the GpuPictures, and its copy only says which frame it was.
	struct Copy {
		std::vector<uint8_t> bytes;
		decode::Picture picture;
		uint64_t clip = 0;
		size_t frame = 0;
		bool onGpu = false;
		DecodeFallback fallback = DecodeFallback::None;
	};

	// The controls of a tick are far fewer than this. One past them, as when OBS does not
	// tick for a while, is dropped, and the log says so at most once a minute. The release
	// of a scrub hold is not, as a scrub must not outlast the input that held it: the room
	// past them fits one release of each hold.
	static constexpr size_t kMaxCommands = 64;
	static constexpr size_t kCommandRoom = kMaxCommands + kScrubHolders * kScrubDirections;

	void command(Control control, int64_t value, std::optional<uint64_t> clip = std::nullopt) noexcept;
	static void apply(Playhead &playhead, const Command &command) noexcept;
	void tickAudio(const Airing &airing, const AudioOutput *output) noexcept;
	bool takeRequest(Request &request, bool wait) noexcept;
	void serve(Request &request) noexcept;
	void decode(Request &request) noexcept;
	void fillAudio() noexcept;
	void sayUnheard(const AudioFill &fill) noexcept;
	void watchMissingAudio(bool due, bool nothingMissing) noexcept;
	// The frame wanted ran out of memory on its way, so it is asked for again after a while.
	void askAgainSoon() noexcept;
	void setCacheBytes(size_t bytes) noexcept;
	// Copies a picture in memory for render(), or publishes one on the GPU; false when
	// render() has nothing new to show.
	bool handOff(const decode::Picture &picture, const Wanted &wanted);
	bool handOffGpu(const decode::Picture &picture, const Wanted &wanted) noexcept;
	// Inside the graphics context, with that picture on screen.
	bool drawFitted(const Shown &shown, PictureRenderer &renderer, uint32_t width, uint32_t height) noexcept;
	// Inside the graphics context. Prepares the GpuPictures for pictures of that size, if
	// it is not, and has the frame on screen handed over again when its generation changed.
	void prepareGpu(uint32_t width, uint32_t height) noexcept;
	// Called when the GpuPictures changes generation.
	void republish() noexcept;
	// Called when the GpuPictures cannot be prepared.
	void decodeInMemory() noexcept;
	void decodeLoop() noexcept;

	DecoderFactory decoders_;
	AudioDecoderFactory audioDecoders_;
	PlayerMemory memory_;
	GpuPictures *gpu_;
	Nanoseconds (*clock_)() noexcept;
	// Why the GpuPictures takes no picture at all, if it said so as the player was made.
	const DecodeFallback neverOnGpu_;

	// Under mutex_, which nobody holds while it waits for the window's: the controls given
	// since the last tick and the pace of the log line for those dropped, the clip loaded
	// last, what the decoding side is asked for, and the state.
	mutable std::mutex mutex_;
	std::condition_variable wake_;
	std::array<Command, kCommandRoom> commands_{};
	size_t commandCount_ = 0;
	FailurePacer drops_;
	uint64_t loads_ = 0;
	bool timesPending_ = false;
	// How many of the commands came before the load.
	size_t loadAt_ = 0;
	std::vector<Nanoseconds> pendingTimes_;
	bool pendingAudio_ = true;
	// The last clip loaded without holding, before which no picture is drawn again: the
	// one among all the loads, and among those a tick took in.
	uint64_t pendingOldest_ = 0;
	uint64_t oldest_ = 0;
	bool gopsPending_ = false;
	std::unique_ptr<GopSource> pendingGops_;
	std::optional<Wanted> wanted_;
	bool republish_ = false;
	bool inMemory_ = false;
	// The size set last, and the one the clip loaded last was loaded with.
	int64_t cacheMiB_ = kDefaultDecodedCacheMiB;
	int64_t loadedCacheMiB_ = kDefaultDecodedCacheMiB;
	uint64_t requests_ = 0;
	bool stopping_ = false;
	PlayerState state_;
	// Takes every control and load as it is given, without a clip, so its rate is the one
	// the playhead will have once a tick applies them.
	Playhead ahead_;
	Airing airing_;
	// Whether the last tick had the audio on, or the one that is running does.
	bool audioWasOn_ = false;
	// As of the last tick.
	Nanoseconds audioEnd_ = Nanoseconds::min();
	bool audioDue_ = false;
	// The clip that has no audio to play, as the decoding side found.
	uint64_t silentClip_ = 0;

	// tick() only. The clip goes to render() through state_.
	Playhead playhead_;
	std::array<Command, kCommandRoom> applying_{};
	std::vector<Nanoseconds> loadingTimes_;
	uint64_t clip_ = 0;
	size_t frames_ = 0;
	// False only for a clip whose GopSource says that it has none. Without a clip what was
	// missing is still told, since a replay on air unloads its last one before the outro.
	bool mayHaveAudio_ = true;
	bool ended_ = false;
	std::optional<Wanted> posted_;
	std::optional<AudioTimeline> timeline_;
	// The clip whose audio the last tick had on, or zero.
	uint64_t heardClip_ = 0;
	// Since when the audio of the clip that is due has been missing, on clock_.
	std::optional<Nanoseconds> missingSince_;
	// Read from any thread.
	std::atomic<uint64_t> missingAudioClip_{0};

	// render() only. The frame the renderer or the GpuPictures holds, and its clip.
	std::optional<Shown> onScreen_;

	// Inside the graphics context only. The size the GpuPictures was last prepared for,
	// whether it ever refused one, after which it is not prepared again, and the generation
	// it had when last looked at.
	uint32_t preparedWidth_ = 0;
	uint32_t preparedHeight_ = 0;
	bool gpuRefused_ = false;
	uint64_t gpuGeneration_ = 0;

	// The decoding side only, for the log lines of the planner's source, which they outlive.
	// Two, so that a failure that passes does not keep the damage found after it, which is
	// read only once, out of the log.
	FailurePacer damagedReads_;
	FailurePacer unavailableReads_;
	FailurePacer unavailableAudio_;

	// The decoding side only. The clip is held here as well as by the planner, so that a
	// planner made for another decoder can take it over; the planner goes before the
	// decoder it gives frames back to.
	std::shared_ptr<GopSource> gops_;
	std::unique_ptr<decode::PictureDecoder> decoder_;
	bool decoderOnGpu_ = false;
	bool saidNotOnGpu_ = false;
	std::unique_ptr<DecodePlanner> planner_;
	// Read from any thread.
	std::atomic<size_t> cacheBytes_{0};
	std::atomic<FrameMemory> framesIn_;
	std::atomic<uint64_t> unplayableAudioClip_{0};
	uint64_t handled_ = 0;
	uint64_t decodingClip_ = 0;
	std::optional<Wanted> decoded_;
	std::optional<Wanted> handedOff_;
	// When to ask for the frame wanted again, on clock_. decoded_ is null while this
	// is set.
	std::optional<Nanoseconds> retryAt_;

	// Filled by the decoding side and read by tick().
	AudioWindow window_;
	// The decoding side only. The filler is of the clip being decoded, and goes before what it
	// uses. A decoder of pictures made anew leaves them alone.
	std::unique_ptr<AudioDecoder> audioDecoder_;
	std::unique_ptr<GopSource> audioGops_;
	std::optional<AudioFiller> filler_;
	// When to make the filler again after memory ran out, on clock_.
	std::optional<Nanoseconds> fillerRetryAt_;
	bool moreAudio_ = false;
	bool saidUnheard_ = false;

	// copies_[back_] belongs to the decoding side and copies_[front_] to render(); under
	// picturesMutex_, ready_ and fresh_, set when ready_ holds a picture render() has
	// not taken, and the size of the last picture on the GPU, for the GpuPictures to be
	// prepared for, and whether nobody has looked at that since it changed.
	std::array<Copy, 3> copies_;
	size_t back_ = 0;
	size_t front_ = 1;
	std::mutex picturesMutex_;
	size_t ready_ = 2;
	bool fresh_ = false;
	uint32_t gpuWidth_ = 0;
	uint32_t gpuHeight_ = 0;
	bool gpuSizeWaits_ = false;

	std::thread thread_;
};

} // namespace tapeloop::obs
