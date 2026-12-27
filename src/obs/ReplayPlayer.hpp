// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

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

#include <array>
#include <atomic>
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

// In thousandths of real time.
inline constexpr std::array<int32_t, 5> kSpeedPresets{250, 500, 750, 1000, 2000};

// What render() draws until the first picture of a clip just loaded is ready.
enum class UntilReady {
	DrawNothing,
	// Of whatever clip before, and for good when none of the new one can be decoded.
	HoldPicture
};

struct PlayerState {
	bool loaded = false;
	bool playing = false;
	bool scrubbing = false;
	// Thousandths of real time; negative plays backwards.
	int32_t rate = 1000;
	Nanoseconds position{0};
	// The clip's first and last frames.
	Nanoseconds start{0};
	Nanoseconds end{0};
	// The frame the playhead is on and the one the last render() drew, as indexes
	// into the clip's frames in time order. A picture held from another clip is none
	// of them.
	size_t frame = 0;
	std::optional<size_t> drawn;
	size_t frames = 0;
	// Of the picture last drawn, of whatever clip, or before the first ever of the
	// one that waits to be: whoever places the source reads it ahead of the render()
	// that draws that one.
	uint32_t width = 0;
	uint32_t height = 0;
	// Of the picture last drawn. A load does not clear it.
	DecodeFallback fallback = DecodeFallback::None;
	// The number load() gave the clip; zero before the first.
	uint64_t clip = 0;
	// The clip played forward to its last frame and stopped there. Reaching an end
	// backwards or by stepping, scrubbing or seeking does not count: whoever did it
	// is still at the controls.
	bool ended = false;
};

struct PlayerMemory {
	// A system size nobody could read leaves room for the default cache and no more.
	MemorySizes sizes{0, uint64_t{4} * kDefaultDecodedCacheBytes};
	// For pictures on the GPU. Those of a picture in memory are in system memory,
	// even from a decoder asked for the GPU.
	FrameMemory onGpu = FrameMemory::System;
};

// Plays one clip at a time. Decoding runs on a thread of the player's own, never on the
// thread of tick() or render(), and the picture on screen follows when it is ready.
// Before start() the caller runs decodeNext() itself.
//
// Controls and load() may come from any thread and take effect at the next tick, in the
// order they were given. Calls to tick() do not overlap, nor do calls to render(), but a
// render() may run while the source ticks: a plugin taking a screenshot may draw the
// source on a thread of its own. Once warm, playing, stepping and scrubbing allocate
// nothing on any of these threads, except what the planner needs for a GOP longer than
// any before it.
//
// Pictures in memory are copied into buffers of the player's own. Pictures on the GPU are
// published into the GpuPictures, which is prepared inside the graphics context, by
// render() or by a tick() that enters it for that alone, with no lock of the player held.
// When it cannot be prepared, the player goes on with another decoder, asked for pictures
// in memory.
//
// A frame that cannot be shown for a reason that may pass is asked for again while the
// playhead stays on it, so that a paused replay shows it without anyone touching the
// controls.
class ReplayPlayer {
public:
	// Called on the decoding thread, so that whatever device it opens is not opened
	// on the caller's. onGpu says whether its pictures may stay on the GPU. Null, or
	// an exception, leaves the clip without pictures, and the next load() tries
	// again.
	using DecoderFactory = std::function<std::unique_ptr<decode::PictureDecoder>(bool onGpu)>;

	// The GpuPictures, if any, outlives the player.
	explicit ReplayPlayer(DecoderFactory decoders, PlayerMemory memory = {}, GpuPictures *gpu = nullptr,
			      Nanoseconds (*clock)() noexcept = steadyTime);
	// The player holds nothing of the graphics context.
	~ReplayPlayer();

	ReplayPlayer(const ReplayPlayer &) = delete;
	ReplayPlayer &operator=(const ReplayPlayer &) = delete;
	ReplayPlayer(ReplayPlayer &&) = delete;
	ReplayPlayer &operator=(ReplayPlayer &&) = delete;

	// False when the thread cannot be created, or after stop(). start() and stop()
	// come from the thread that owns the player.
	bool start() noexcept;
	// Waits for the frame being decoded. Nothing is decoded after it.
	void stop() noexcept;

	// Paused on the clip's first frame at the speed the previous one had. Null, or a
	// clip with no frames, leaves nothing to show. Returns the clip's number, which
	// state() reports once a tick took the clip in, or zero, with nothing changed,
	// when memory runs out.
	uint64_t load(std::unique_ptr<GopSource> gops, UntilReady untilReady = UntilReady::DrawNothing) noexcept;

	// In MiB, for the clips loaded from now on, and kept within cacheBounds(). From
	// any thread, as the two below.
	void setCacheSize(int64_t mib) noexcept;
	// For the memory the last picture decoded was in or, before the first, the memory
	// pictures are expected in.
	DecodedCacheBounds cacheBounds() const noexcept;
	// The cap on the decoded frames of the clip the decoder took last; zero before
	// the first.
	size_t cacheBytes() const noexcept { return cacheBytes_; }

	void play() noexcept;
	void pause() noexcept;
	void togglePause() noexcept;
	// Thousandths of real time; negative plays backwards. Zero pauses.
	void setRate(int32_t rate) noexcept;
	// To the next speed of kSpeedPresets, keeping the direction and the play state.
	void faster() noexcept;
	void slower() noexcept;
	void normalSpeed() noexcept;
	void reverse() noexcept;
	// Pauses, and moves by whole frames.
	void step(int frames) noexcept;
	void seek(Nanoseconds time) noexcept;
	// From the first frame of the clip loaded last, which state() reports only after
	// a tick. One given for a clip, by its number, is dropped when that is not the
	// last one loaded.
	void seekFromStart(Nanoseconds offset, std::optional<uint64_t> clip = std::nullopt) noexcept;
	// As the Playhead's. A release is never dropped, however many controls came
	// before it.
	void holdScrub(ScrubHolder holder, ScrubDirection direction) noexcept;
	void releaseScrub(ScrubHolder holder, ScrubDirection direction) noexcept;

	// Not with a lock held that a thread inside the graphics context may wait for.
	void tick(Nanoseconds elapsed) noexcept;
	// Inside the graphics context, with the same renderer on every call. Fits the
	// picture into width by height, centered, as whoever draws has placed the source
	// by the size of the picture before and would stretch one of another shape; at
	// its own size when both are zero. False when there is nothing to draw.
	bool render(PictureRenderer &renderer, uint32_t width, uint32_t height) noexcept;
	// False when there was nothing to do.
	bool decodeNext() noexcept;

	PlayerState state() const noexcept;
	// Once the next tick has applied the controls given so far, which state() reports
	// only after it.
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
	// republish asks for the frame on screen again, and inMemory for pictures in
	// memory from now on.
	struct Request {
		bool newClip = false;
		uint64_t clip = 0;
		std::unique_ptr<GopSource> gops;
		std::optional<Wanted> wanted;
		bool republish = false;
		bool inMemory = false;
		int64_t cacheMiB = 0;
	};
	// The decoding side fills one while render() reads another, and the third holds
	// the newest one ready. For a picture on the GPU it only says which frame it was.
	struct Copy {
		std::vector<uint8_t> bytes;
		decode::Picture picture;
		uint64_t clip = 0;
		size_t frame = 0;
		bool onGpu = false;
		DecodeFallback fallback = DecodeFallback::None;
	};

	// The controls of a tick are far fewer than this, and one past them is dropped,
	// as when OBS does not tick for a while. The release of a scrub hold is not, as a
	// scrub must not outlast the input that held it: the room past them fits one
	// release of each hold.
	static constexpr size_t kMaxCommands = 64;
	static constexpr size_t kCommandRoom = kMaxCommands + kScrubHolders * kScrubDirections;

	void command(Control control, int64_t value, std::optional<uint64_t> clip = std::nullopt) noexcept;
	static void apply(Playhead &playhead, const Command &command) noexcept;
	bool takeRequest(Request &request, bool wait) noexcept;
	void decode(Request &request) noexcept;
	// For when memory ran out before the frame wanted was ready.
	void askAgainSoon() noexcept;
	void setCacheBytes(size_t bytes) noexcept;
	// False when render() has nothing new to show.
	bool handOff(const decode::Picture &picture, const Wanted &wanted);
	bool handOffGpu(const decode::Picture &picture, const Wanted &wanted) noexcept;
	// Inside the graphics context, with that picture on screen.
	bool drawFitted(const Shown &shown, PictureRenderer &renderer, uint32_t width, uint32_t height) noexcept;
	// Inside the graphics context. Also has the frame on screen handed over again
	// when the generation changed.
	void prepareGpu(uint32_t width, uint32_t height) noexcept;
	void republish() noexcept;
	void decodeInMemory() noexcept;
	void decodeLoop() noexcept;

	DecoderFactory decoders_;
	PlayerMemory memory_;
	GpuPictures *gpu_;
	Nanoseconds (*clock_)() noexcept;
	// None unless the GpuPictures refused every picture from the start.
	const DecodeFallback neverOnGpu_;

	// Under mutex_, down to ahead_.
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
	// The last clip loaded without holding, before which no picture is drawn again:
	// among all the loads, and among those a tick took in.
	uint64_t pendingOldest_ = 0;
	uint64_t oldest_ = 0;
	bool gopsPending_ = false;
	std::unique_ptr<GopSource> pendingGops_;
	std::optional<Wanted> wanted_;
	bool republish_ = false;
	bool inMemory_ = false;
	// The size set last, and the one of the clip loaded last.
	int64_t cacheMiB_ = kDefaultDecodedCacheMiB;
	int64_t loadedCacheMiB_ = kDefaultDecodedCacheMiB;
	uint64_t requests_ = 0;
	bool stopping_ = false;
	PlayerState state_;
	// Takes every control and load as it is given, for rateAhead().
	Playhead ahead_;

	// tick() only.
	Playhead playhead_;
	std::array<Command, kCommandRoom> applying_{};
	std::vector<Nanoseconds> loadingTimes_;
	uint64_t clip_ = 0;
	size_t frames_ = 0;
	bool ended_ = false;
	std::optional<Wanted> posted_;

	// render() only: what the renderer or the GpuPictures holds.
	std::optional<Shown> onScreen_;

	// Inside the graphics context only. After a refusal the GpuPictures is not
	// prepared again.
	uint32_t preparedWidth_ = 0;
	uint32_t preparedHeight_ = 0;
	bool gpuRefused_ = false;
	uint64_t gpuGeneration_ = 0;

	// The decoding side only. The planner's source logs through these, and they
	// outlive it. Two, so that a failure that passes does not keep the damage found
	// after it, which is read only once, out of the log.
	FailurePacer damagedReads_;
	FailurePacer unavailableReads_;

	// The decoding side only. The clip is held here as well as by the planner, so
	// that a planner made for another decoder can take it over; the planner goes
	// before the decoder it gives frames back to.
	std::shared_ptr<GopSource> gops_;
	std::unique_ptr<decode::PictureDecoder> decoder_;
	bool decoderOnGpu_ = false;
	bool saidNotOnGpu_ = false;
	std::unique_ptr<DecodePlanner> planner_;
	// Read from any thread.
	std::atomic<size_t> cacheBytes_{0};
	std::atomic<FrameMemory> framesIn_;
	uint64_t handled_ = 0;
	uint64_t decodingClip_ = 0;
	std::optional<Wanted> decoded_;
	std::optional<Wanted> handedOff_;
	// On clock_. decoded_ is null while this is set.
	std::optional<Nanoseconds> retryAt_;

	// copies_[back_] belongs to the decoding side and copies_[front_] to render().
	// The rest is under picturesMutex_: ready_, fresh_ (set while render() has not
	// taken ready_), the size to prepare the GpuPictures for, and gpuSizeWaits_ (set
	// while nobody has looked at that size).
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
