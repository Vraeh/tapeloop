// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "AllocationCounter.hpp"
#include "LogCounter.hpp"
#include "ObsFixture.hpp"
#include "PlayerClips.hpp"
#include "TestPattern.hpp"

#include "core/Clip.hpp"
#include "core/FrameDecoder.hpp"
#include "core/GopReader.hpp"
#include "core/GopSource.hpp"
#include "core/MediaTime.hpp"
#include "core/Playhead.hpp"
#include "decode/FFmpegDecoder.hpp"
#include "decode/Picture.hpp"
#include "decode/PictureDecoder.hpp"
#include "obs/GpuPictures.hpp"
#include "obs/PictureRenderer.hpp"
#include "obs/ReplayPlayer.hpp"

#include <catch2/catch_test_macros.hpp>
#include <obs.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <future>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <span>
#include <stdexcept>
#include <thread>
#include <utility>
#include <vector>

using namespace std::chrono_literals;
using tapeloop::Clip;
using tapeloop::ClipGops;
using tapeloop::DecodedFrame;
using tapeloop::DecodeFallback;
using tapeloop::DecodeStatus;
using tapeloop::FrameMemory;
using tapeloop::GopFailure;
using tapeloop::GopRead;
using tapeloop::kGopRetryInterval;
using tapeloop::Nanoseconds;
using tapeloop::ScrubDirection;
using tapeloop::ScrubHolder;
using tapeloop::VideoCodec;
using tapeloop::decode::FFmpegDecoder;
using tapeloop::decode::Picture;
using tapeloop::decode::PictureDecoder;
using tapeloop::decode::PixelLayout;
using tapeloop::obs::GpuPictures;
using tapeloop::obs::PictureRenderer;
using tapeloop::obs::PlayerMemory;
using tapeloop::obs::PlayerState;
using tapeloop::obs::ReplayPlayer;
using tapeloop::obs::UntilReady;
using tapeloop::test::AllocationCounter;
using tapeloop::test::AllocationFailure;
using tapeloop::test::captureClip;
using tapeloop::test::expectedFrames;
using tapeloop::test::ExpectedFrame;
using tapeloop::test::gopStarts;
using tapeloop::test::kClipHeight;
using tapeloop::test::kClipWidth;
using tapeloop::test::ObsFixture;
using tapeloop::test::LogCounter;
using tapeloop::test::waitFor;

namespace {

// One frame of a 60 Hz canvas.
constexpr Nanoseconds kTick{16'666'667};

std::unique_ptr<PictureDecoder> makeDecoder(bool)
{
	return std::make_unique<FFmpegDecoder>();
}

std::unique_ptr<ClipGops> gopsOf(const Clip &clip)
{
	return std::make_unique<ClipGops>(clip);
}

// The planner's and the player's clock, moved by hand.
Nanoseconds testTime{0};

using Clock = Nanoseconds (*)() noexcept;

Clock handClock()
{
	testTime = 0ns;
	return []() noexcept {
		return testTime;
	};
}

// What the GOPs of a test's clip share with the test: how a read fails, if it does, whether
// they are in memory, and how many reads there were.
struct ReadMeter {
	std::atomic<bool> gone{false};
	std::atomic<bool> damaged{false};
	std::atomic<bool> inMemory{false};
	std::atomic<int> reads{0};
};

class MeteredGops final : public tapeloop::GopSource {
public:
	MeteredGops(const Clip &clip, ReadMeter &meter) : gops_(clip), meter_(meter) {}

	size_t gopCount() const noexcept override { return gops_.gopCount(); }
	size_t packetCount(size_t gop) const noexcept override { return gops_.packetCount(gop); }
	tapeloop::FrameLocation locate(Nanoseconds t) const noexcept override { return gops_.locate(t); }
	std::vector<Nanoseconds> frameTimes() const override { return gops_.frameTimes(); }
	GopRead read(size_t gop) noexcept override
	{
		++meter_.reads;
		if (meter_.gone || meter_.damaged) {
			return {nullptr, meter_.gone ? GopFailure::Unavailable : GopFailure::Damaged, "a test"};
		}
		return gops_.read(gop);
	}
	bool inMemory(size_t) const noexcept override { return meter_.inMemory; }

private:
	ClipGops gops_;
	ReadMeter &meter_;
};

struct Shown {
	bool drawn = false;
	std::optional<uint32_t> number;
};

struct Area {
	uint32_t left = 0;
	uint32_t top = 0;
	uint32_t width = 0;
	uint32_t height = 0;

	bool operator==(const Area &) const = default;
};

// Stands in for the source: a renderer and a target to draw into, made and destroyed
// inside the graphics context, and the test thread in place of the player's own.
class Screen {
public:
	Screen()
	{
		obs_enter_graphics();
		renderer_.emplace();
		target_ = gs_texrender_create(GS_RGBA, GS_ZS_NONE);
		stage_ = gs_stagesurface_create(kClipWidth, kClipHeight, GS_RGBA);
		obs_leave_graphics();
		REQUIRE(target_);
		REQUIRE(stage_);
	}

	~Screen()
	{
		obs_enter_graphics();
		renderer_.reset();
		gs_stagesurface_destroy(stage_);
		gs_texrender_destroy(target_);
		obs_leave_graphics();
	}

	Screen(const Screen &) = delete;
	Screen &operator=(const Screen &) = delete;

	// What render() draws, read back unless asked not to. Counts the allocations of
	// render() alone into allocations when given.
	Shown draw(ReplayPlayer &player, bool read = true, size_t *allocations = nullptr)
	{
		Shown shown;
		obs_enter_graphics();
		const bool began = begin();
		if (began) {
			if (allocations) {
				const AllocationCounter counter;
				shown.drawn = player.render(*renderer_, width_, height_);
				*allocations += counter.count();
			} else {
				shown.drawn = player.render(*renderer_, width_, height_);
			}
			gs_texrender_end(target_);
		}
		uint8_t *data = nullptr;
		uint32_t stride = 0;
		bool mapped = false;
		if (shown.drawn && read) {
			gs_stage_texture(stage_, gs_texrender_get_texture(target_));
			mapped = gs_stagesurface_map(stage_, &data, &stride);
			if (mapped) {
				for (size_t i = 0; i < reds_.size(); ++i) {
					const uint8_t *pixel = data + (i / kClipWidth) * stride + (i % kClipWidth) * 4;
					reds_[i] = pixel[0];
					alphas_[i] = pixel[3];
				}
				gs_stagesurface_unmap(stage_);
			}
		}
		obs_leave_graphics();
		REQUIRE(began);
		if (shown.drawn && read) {
			REQUIRE(mapped);
			shown.number = tapeloop::test::readFrameNumber(
				reds_.data(), kClipWidth, static_cast<int>(kClipWidth), static_cast<int>(kClipHeight));
		}
		return shown;
	}

	// What render() covers of the target when asked for width by height.
	Area covered(ReplayPlayer &player, uint32_t width, uint32_t height)
	{
		width_ = width;
		height_ = height;
		const bool drawn = draw(player).drawn;
		width_ = kClipWidth;
		height_ = kClipHeight;
		REQUIRE(drawn);
		uint32_t left = kClipWidth;
		uint32_t top = kClipHeight;
		uint32_t right = 0;
		uint32_t bottom = 0;
		for (uint32_t y = 0; y < kClipHeight; ++y) {
			for (uint32_t x = 0; x < kClipWidth; ++x) {
				if (alphas_[size_t{y} * kClipWidth + x] != 0) {
					left = std::min(left, x);
					top = std::min(top, y);
					right = std::max(right, x + 1);
					bottom = std::max(bottom, y + 1);
				}
			}
		}
		REQUIRE(left < right);
		return {left, top, right - left, bottom - top};
	}

	// What render() returns, without a read back or a check, so that a thread other
	// than the test's can call it.
	bool drawUnchecked(ReplayPlayer &player) noexcept
	{
		bool drawn = false;
		obs_enter_graphics();
		if (begin()) {
			drawn = player.render(*renderer_, kClipWidth, kClipHeight);
			gs_texrender_end(target_);
		}
		obs_leave_graphics();
		return drawn;
	}

	// A tick of the source: the playhead moves, whatever it asked for is decoded, and
	// the frame is drawn.
	Shown frame(ReplayPlayer &player, Nanoseconds elapsed = kTick)
	{
		player.tick(elapsed);
		decodeAll(player);
		return draw(player);
	}

	static void decodeAll(ReplayPlayer &player)
	{
		// One tick asks for one frame at most, so a third pass means the player spins.
		size_t passes = 0;
		while (player.decodeNext()) {
			REQUIRE(++passes < 3);
		}
	}

private:
	// Inside the graphics context.
	bool begin() noexcept
	{
		gs_texrender_reset(target_);
		if (!gs_texrender_begin(target_, kClipWidth, kClipHeight)) {
			return false;
		}
		vec4 clear;
		vec4_zero(&clear);
		gs_clear(GS_CLEAR_COLOR, &clear, 0.0f, 0);
		gs_ortho(0.0f, static_cast<float>(kClipWidth), 0.0f, static_cast<float>(kClipHeight), -100.0f, 100.0f);
		// The device culls back faces until OBS's video thread first renders.
		gs_set_cull_mode(GS_NEITHER);
		gs_enable_depth_test(false);
		return true;
	}

	std::optional<PictureRenderer> renderer_;
	gs_texrender_t *target_ = nullptr;
	gs_stagesurf_t *stage_ = nullptr;
	std::vector<uint8_t> reds_ = std::vector<uint8_t>(size_t{kClipWidth} * kClipHeight);
	std::vector<uint8_t> alphas_ = std::vector<uint8_t>(size_t{kClipWidth} * kClipHeight);
	// What draw() asks render() for.
	uint32_t width_ = kClipWidth;
	uint32_t height_ = kClipHeight;
};

// A tick, then the frame on screen must be the one the playhead is on.
PlayerState checkTick(Screen &screen, ReplayPlayer &player, const std::vector<ExpectedFrame> &expected,
		      Nanoseconds elapsed = kTick)
{
	const Shown shown = screen.frame(player, elapsed);
	const PlayerState state = player.state();
	CAPTURE(state.frame, state.position.count(), state.rate);
	REQUIRE(state.loaded);
	REQUIRE(state.frames == expected.size());
	REQUIRE(state.frame < expected.size());
	// The frame on screen is the last one starting at or before the position.
	CHECK(expected[state.frame].time <= state.position);
	if (state.frame + 1 < expected.size()) {
		CHECK(state.position < expected[state.frame + 1].time);
	}
	REQUIRE(shown.drawn);
	REQUIRE(state.drawn == state.frame);
	CHECK(state.width == kClipWidth);
	CHECK(state.height == kClipHeight);
	CHECK(shown.number == expected[state.frame].number);
	return state;
}

// Shows the first frame of the clip loaded last. A picture on the GPU of a size the
// GpuPictures is not prepared for takes one render more: that render prepares it, and
// the decoder hands the picture over again.
void showFirst(Screen &screen, ReplayPlayer &player, const std::vector<ExpectedFrame> &expected, bool preparing)
{
	player.tick(0ns);
	Screen::decodeAll(player);
	if (preparing) {
		REQUIRE_FALSE(screen.draw(player).drawn);
		Screen::decodeAll(player);
	}
	const Shown shown = screen.draw(player);
	REQUIRE(shown.drawn);
	CHECK(shown.number == expected.front().number);
	CHECK(player.state().drawn == size_t{0});
}

// Stands in for SharedPictures where there is no Direct3D 11: the decoding side writes
// two NV12 pictures in memory, and latch() uploads the newest one into a pair of
// textures, which prepare() sets aside while it is on screen. rebuild() does to it what a
// device rebuild does to SharedPictures.
class FakeGpuPictures final : public GpuPictures {
public:
	FakeGpuPictures() = default;

	~FakeGpuPictures() override
	{
		obs_enter_graphics();
		destroyTextures(false);
		destroySetAside();
		obs_leave_graphics();
	}

	FakeGpuPictures(const FakeGpuPictures &) = delete;
	FakeGpuPictures &operator=(const FakeGpuPictures &) = delete;
	FakeGpuPictures(FakeGpuPictures &&) = delete;
	FakeGpuPictures &operator=(FakeGpuPictures &&) = delete;

	bool prepare(uint32_t width, uint32_t height) noexcept override
	{
		++prepares;
		refused_ = refuse;
		if (refuse != DecodeFallback::None) {
			return false;
		}
		if (luma_ && width == width_ && height == height_) {
			return true;
		}
		destroyTextures(true);
		luma_ = gs_texture_create(width, height, GS_R8, 1, nullptr, GS_DYNAMIC);
		chroma_ = gs_texture_create(width / 2, height / 2, GS_R8G8, 1, nullptr, GS_DYNAMIC);
		if (!luma_ || !chroma_) {
			destroyTextures(false);
			return false;
		}
		const std::lock_guard lock(mutex_);
		try {
			for (Slot &slot : slots_) {
				slot.luma.resize(size_t{width} * height);
				slot.chroma.resize(size_t{width} * (height / 2));
			}
		} catch (...) {
			return false;
		}
		width_ = width;
		height_ = height;
		++generation_;
		return true;
	}

	DecodeFallback refusal() const noexcept override { return refused_; }

	bool publish(const Picture &picture, Tag tag) noexcept override
	{
		const std::lock_guard lock(mutex_);
		if (width_ == 0 || picture.width != width_ || picture.height != height_) {
			return false;
		}
		const int target = drawing_ == 0 ? 1 : 0;
		Slot &slot = slots_[static_cast<size_t>(target)];
		for (uint32_t row = 0; row < height_; ++row) {
			std::memcpy(slot.luma.data() + size_t{row} * width_,
				    picture.planes[0] + size_t{row} * picture.strides[0], width_);
		}
		for (uint32_t row = 0; row < height_ / 2; ++row) {
			uint8_t *to = slot.chroma.data() + size_t{row} * width_;
			const uint8_t *u = picture.planes[1] + size_t{row} * picture.strides[1];
			if (picture.layout == PixelLayout::Nv12) {
				std::memcpy(to, u, width_);
				continue;
			}
			const uint8_t *v = picture.planes[2] + size_t{row} * picture.strides[2];
			for (uint32_t x = 0; x < width_ / 2; ++x) {
				to[size_t{x} * 2] = u[x];
				to[size_t{x} * 2 + 1] = v[x];
			}
		}
		slot.colors = picture;
		slot.colors.planes = {};
		slot.colors.strides = {};
		slot.colors.texture = nullptr;
		slot.tag = tag;
		ready_ = target;
		++publishes;
		return true;
	}

	std::optional<Tag> latch() noexcept override
	{
		const std::lock_guard lock(mutex_);
		if (ready_ >= 0 && !busy) {
			drawing_ = std::exchange(ready_, -1);
			const Slot &slot = slots_[static_cast<size_t>(drawing_)];
			// Rows of interleaved chroma are as long as rows of luma.
			gs_texture_set_image(luma_, slot.luma.data(), width_, false);
			gs_texture_set_image(chroma_, slot.chroma.data(), width_, false);
			destroySetAside();
		}
		if (drawing_ < 0) {
			return setAside_.luma ? std::optional(setAside_.tag) : std::nullopt;
		}
		return slots_[static_cast<size_t>(drawing_)].tag;
	}

	bool draw(PictureRenderer &renderer, uint32_t width, uint32_t height) noexcept override
	{
		Picture colors;
		{
			const std::lock_guard lock(mutex_);
			if (drawing_ < 0) {
				return setAside_.luma && renderer.drawNv12(setAside_.luma, setAside_.chroma,
									   setAside_.colors, width, height);
			}
			colors = slots_[static_cast<size_t>(drawing_)].colors;
		}
		return renderer.drawNv12(luma_, chroma_, colors, width, height);
	}

	uint64_t generation() const noexcept override
	{
		const std::lock_guard lock(mutex_);
		return generation_;
	}

	// The textures are still there, with nothing in them, but for the ones set aside.
	// SharedPictures counts the release and the rebuild.
	void rebuild() noexcept
	{
		obs_enter_graphics();
		destroySetAside();
		obs_leave_graphics();
		const std::lock_guard lock(mutex_);
		ready_ = -1;
		drawing_ = -1;
		generation_ += 2;
	}

	// Refuses every prepare(), and says so before the first.
	void refuseFromTheStart(DecodeFallback reason) noexcept
	{
		refuse = reason;
		refused_ = reason;
	}

	// The graphics thread's: with what prepare() refuses, and whether latch() cannot take
	// the picture published last, as when the decoder's device still holds the texture it
	// is in.
	DecodeFallback refuse = DecodeFallback::None;
	bool busy = false;
	int prepares = 0;
	// The decoding thread's.
	std::atomic<size_t> publishes{0};

private:
	struct Slot {
		std::vector<uint8_t> luma;
		std::vector<uint8_t> chroma;
		Picture colors;
		Tag tag;
	};
	struct SetAside {
		gs_texture_t *luma = nullptr;
		gs_texture_t *chroma = nullptr;
		Picture colors;
		Tag tag;
	};

	void destroyTextures(bool keepDrawing) noexcept
	{
		{
			const std::lock_guard lock(mutex_);
			if (keepDrawing && drawing_ >= 0) {
				const Slot &slot = slots_[static_cast<size_t>(drawing_)];
				setAside_ = {std::exchange(luma_, nullptr), std::exchange(chroma_, nullptr),
					     slot.colors, slot.tag};
			}
			width_ = 0;
			height_ = 0;
			ready_ = -1;
			drawing_ = -1;
			++generation_;
		}
		gs_texture_destroy(luma_);
		gs_texture_destroy(chroma_);
		luma_ = nullptr;
		chroma_ = nullptr;
	}

	void destroySetAside() noexcept
	{
		gs_texture_destroy(setAside_.luma);
		gs_texture_destroy(setAside_.chroma);
		setAside_ = {};
	}

	// The graphics thread's.
	gs_texture_t *luma_ = nullptr;
	gs_texture_t *chroma_ = nullptr;
	SetAside setAside_;
	mutable std::mutex mutex_;
	std::array<Slot, 2> slots_;
	uint32_t width_ = 0;
	uint32_t height_ = 0;
	int ready_ = -1;
	int drawing_ = -1;
	uint64_t generation_ = 0;
	DecodeFallback refused_ = DecodeFallback::None;
};

// Passes every call to the GpuPictures it wraps, and once asked holds the next draw()
// on its way in until released: a render() caught halfway, as one on a thread other
// than the source's is while the source ticks. Waits are bounded, so that a test gone
// wrong fails instead of hanging.
class HeldDraw final : public GpuPictures {
public:
	explicit HeldDraw(GpuPictures &pictures) : pictures_(pictures) {}

	bool prepare(uint32_t width, uint32_t height) noexcept override { return pictures_.prepare(width, height); }
	DecodeFallback refusal() const noexcept override { return pictures_.refusal(); }
	bool publish(const Picture &picture, Tag tag) noexcept override { return pictures_.publish(picture, tag); }
	std::optional<Tag> latch() noexcept override { return pictures_.latch(); }
	uint64_t generation() const noexcept override { return pictures_.generation(); }

	bool draw(PictureRenderer &renderer, uint32_t width, uint32_t height) noexcept override
	{
		{
			std::unique_lock lock(mutex_);
			if (holding_) {
				held_ = true;
				changed_.notify_all();
				changed_.wait_for(lock, kLimit, [this] { return !holding_; });
			}
		}
		return pictures_.draw(renderer, width, height);
	}

	void hold() noexcept
	{
		const std::lock_guard lock(mutex_);
		holding_ = true;
		held_ = false;
	}

	// Whether a draw() came in and is held.
	bool waitForDraw() noexcept
	{
		std::unique_lock lock(mutex_);
		return changed_.wait_for(lock, kLimit, [this] { return held_; });
	}

	void release() noexcept
	{
		{
			const std::lock_guard lock(mutex_);
			holding_ = false;
		}
		changed_.notify_all();
	}

private:
	static constexpr std::chrono::seconds kLimit{10};

	GpuPictures &pictures_;
	std::mutex mutex_;
	std::condition_variable changed_;
	bool holding_ = false;
	bool held_ = false;
};

// What a picture said to be on the GPU points at, for a decoder that has none.
int gpuTexture = 0;

// What the decoders of a test's player share with the test: whether their pictures are
// on the GPU, how much smaller than the clip they say they are, how many were asked for,
// and how many decoders were made for each kind of picture.
struct GpuMeter {
	std::atomic<bool> onGpu{true};
	std::atomic<bool> empty{false};
	std::atomic<uint32_t> crop{0};
	std::atomic<size_t> pictures{0};
	std::atomic<size_t> gpuDecoders{0};
	std::atomic<size_t> memoryDecoders{0};
};

// An FFmpegDecoder whose pictures say they are on the GPU while the meter says so, as a
// hardware decoder's are, and keep their planes for FakeGpuPictures to read. One asked
// for pictures in memory gives them in memory. No frame has a picture while the meter
// says it is empty.
class GpuDecoder final : public PictureDecoder {
public:
	GpuDecoder(GpuMeter &meter, bool onGpu) : meter_(meter), onGpu_(onGpu) {}

	DecodeStatus open(VideoCodec codec, std::span<const uint8_t> config) noexcept override
	{
		return decoder_.open(codec, config);
	}

	DecodeStatus send(std::span<const uint8_t> data, int64_t pts, int64_t dts) noexcept override
	{
		return decoder_.send(data, pts, dts);
	}

	DecodeStatus receive(DecodedFrame &frame) noexcept override { return decoder_.receive(frame); }
	DecodeStatus flush() noexcept override { return decoder_.flush(); }
	void reset() noexcept override { decoder_.reset(); }
	void release(const DecodedFrame &frame) noexcept override { decoder_.release(frame); }
	void close() noexcept override { decoder_.close(); }

	std::optional<Picture> picture(const DecodedFrame &frame) const noexcept override
	{
		++meter_.pictures;
		if (meter_.empty) {
			return std::nullopt;
		}
		std::optional<Picture> picture = decoder_.picture(frame);
		if (picture) {
			picture->width -= meter_.crop;
			picture->height -= meter_.crop;
			if (onGpu_ && meter_.onGpu) {
				picture->texture = &gpuTexture;
			}
		}
		return picture;
	}

	static ReplayPlayer::DecoderFactory factory(GpuMeter &meter)
	{
		return [&meter](bool onGpu) -> std::unique_ptr<PictureDecoder> {
			++(onGpu ? meter.gpuDecoders : meter.memoryDecoders);
			return std::make_unique<GpuDecoder>(meter, onGpu);
		};
	}

private:
	GpuMeter &meter_;
	bool onGpu_;
	FFmpegDecoder decoder_;
};

} // namespace

TEST_CASE_METHOD(ObsFixture, "the replay player shows the frame its playhead is on at every speed, either way",
		 "[obs][player]")
{
	const Clip clip = captureClip(4);
	REQUIRE(clip.gops().size() >= 4);
	const std::vector<ExpectedFrame> expected = expectedFrames(clip);
	const std::vector<size_t> starts = gopStarts(clip, expected);
	// A boundary with a GOP on each side, which every run crosses.
	const size_t boundary = starts[1];
	REQUIRE(boundary >= 8);

	Screen screen;
	ReplayPlayer player(makeDecoder);
	REQUIRE(player.load(gopsOf(clip)));
	PlayerState state = checkTick(screen, player, expected, 0ns);
	CHECK(state.frame == 0);
	CHECK_FALSE(state.playing);

	for (const int32_t rate : {250, 500, 750, 1000, 2000, 4000}) {
		for (const int32_t sign : {1, -1}) {
			CAPTURE(rate * sign);
			player.setRate(rate * sign);
			player.seek(expected[sign > 0 ? boundary - 4 : boundary + 3].time);
			player.play();
			state = checkTick(screen, player, expected);
			CHECK(state.playing);
			CHECK(state.rate == rate * sign);
			size_t previous = state.frame;
			bool crossed = false;
			for (int tick = 0; tick < 120 && state.playing; ++tick) {
				state = checkTick(screen, player, expected);
				CHECK((sign > 0 ? state.frame >= previous : state.frame <= previous));
				previous = state.frame;
				crossed = crossed || (sign > 0 ? state.frame >= boundary : state.frame < boundary);
			}
			CHECK(crossed);
		}
	}
}

TEST_CASE_METHOD(ObsFixture, "the replay player steps, seeks, scrubs, reverses and pauses on the frame shown",
		 "[obs][player]")
{
	// The last GOP may have just begun when the capture stops.
	const Clip clip = captureClip(5);
	REQUIRE(clip.gops().size() >= 5);
	const std::vector<ExpectedFrame> expected = expectedFrames(clip);
	const std::vector<size_t> starts = gopStarts(clip, expected);

	Screen screen;
	ReplayPlayer player(makeDecoder);
	REQUIRE(player.load(gopsOf(clip)));
	checkTick(screen, player, expected, 0ns);

	SECTION("stepping goes frame by frame across GOPs, both ways")
	{
		const size_t last = starts[1] + 2;
		for (size_t frame = 1; frame <= last; ++frame) {
			player.step(1);
			const PlayerState state = checkTick(screen, player, expected);
			CHECK(state.frame == frame);
			CHECK_FALSE(state.playing);
		}
		for (size_t frame = last; frame-- > 0;) {
			player.step(-1);
			CHECK(checkTick(screen, player, expected).frame == frame);
		}
		player.step(static_cast<int>(starts[2]) + 1);
		CHECK(checkTick(screen, player, expected).frame == starts[2] + 1);
		player.step(-static_cast<int>(starts[1]));
		CHECK(checkTick(screen, player, expected).frame == starts[2] + 1 - starts[1]);
		// Stepping stops at either end.
		player.step(-100'000);
		CHECK(checkTick(screen, player, expected).frame == 0);
		player.step(100'000);
		CHECK(checkTick(screen, player, expected).frame == expected.size() - 1);
	}

	SECTION("seeking lands on the frame at that time, in any order")
	{
		// A stride that shares no factor with the frame count visits every frame once.
		size_t stride = 37;
		while (expected.size() % stride == 0) {
			++stride;
		}
		for (size_t i = 0; i < expected.size(); ++i) {
			const size_t frame = i * stride % expected.size();
			// Between two frames is the earlier one.
			const Nanoseconds within = frame + 1 < expected.size() ? 1ms : 0ms;
			player.seek(expected[frame].time + within);
			CHECK(checkTick(screen, player, expected).frame == frame);
		}
		player.seek(Nanoseconds::min());
		CHECK(checkTick(screen, player, expected).frame == 0);
		player.seek(Nanoseconds::max());
		CHECK(checkTick(screen, player, expected).frame == expected.size() - 1);
	}

	SECTION("scrubbing goes either way and then resumes what was going on")
	{
		player.setRate(500);
		player.seek(expected[starts[1] + 2].time);
		player.play();
		PlayerState state = checkTick(screen, player, expected);
		player.holdScrub(ScrubHolder::Hotkeys, ScrubDirection::Backward);
		size_t previous = state.frame;
		for (int tick = 0; tick < 30; ++tick) {
			state = checkTick(screen, player, expected);
			CHECK(state.scrubbing);
			CHECK(state.frame <= previous);
			previous = state.frame;
		}
		CHECK(state.frame < starts[1]);

		player.holdScrub(ScrubHolder::Hotkeys, ScrubDirection::Forward);
		for (int tick = 0; tick < 30; ++tick) {
			state = checkTick(screen, player, expected);
			CHECK(state.frame >= previous);
			previous = state.frame;
		}
		CHECK(state.frame > starts[1]);

		player.releaseScrub(ScrubHolder::Hotkeys, ScrubDirection::Backward);
		player.releaseScrub(ScrubHolder::Hotkeys, ScrubDirection::Forward);
		state = checkTick(screen, player, expected);
		CHECK_FALSE(state.scrubbing);
		CHECK(state.playing);
		CHECK(state.rate == 500);
		for (int tick = 0; tick < 10; ++tick) {
			state = checkTick(screen, player, expected);
			CHECK(state.frame >= previous);
			previous = state.frame;
		}
	}

	SECTION("a scrub goes on while any input holds it, the way of the latest")
	{
		player.seek(expected[starts[1]].time);
		PlayerState state = checkTick(screen, player, expected);
		size_t previous = state.frame;
		player.holdScrub(ScrubHolder::Hotkeys, ScrubDirection::Forward);
		player.holdScrub(ScrubHolder::Hotkeys, ScrubDirection::Backward);
		for (int tick = 0; tick < 10; ++tick) {
			state = checkTick(screen, player, expected);
			CHECK(state.frame <= previous);
			previous = state.frame;
		}
		CHECK(state.frame < starts[1]);

		// Letting go of the latest key goes on with the one still held.
		player.releaseScrub(ScrubHolder::Hotkeys, ScrubDirection::Backward);
		const size_t turned = previous;
		for (int tick = 0; tick < 30; ++tick) {
			state = checkTick(screen, player, expected);
			CHECK(state.scrubbing);
			CHECK(state.frame >= previous);
			previous = state.frame;
		}
		CHECK(state.frame > turned);

		// Neither the dock nor the keys let go of a hold the other took.
		player.holdScrub(ScrubHolder::Dock, ScrubDirection::Forward);
		player.releaseScrub(ScrubHolder::Hotkeys, ScrubDirection::Backward);
		player.releaseScrub(ScrubHolder::Hotkeys, ScrubDirection::Forward);
		CHECK(checkTick(screen, player, expected).scrubbing);
		player.holdScrub(ScrubHolder::Hotkeys, ScrubDirection::Forward);
		player.releaseScrub(ScrubHolder::Dock, ScrubDirection::Forward);
		CHECK(checkTick(screen, player, expected).scrubbing);
		player.releaseScrub(ScrubHolder::Hotkeys, ScrubDirection::Forward);
		state = checkTick(screen, player, expected);
		CHECK_FALSE(state.scrubbing);
		CHECK_FALSE(state.playing);

		// A new clip forgets every hold, so a release after it starts nothing.
		player.holdScrub(ScrubHolder::Dock, ScrubDirection::Backward);
		player.holdScrub(ScrubHolder::Hotkeys, ScrubDirection::Forward);
		CHECK(checkTick(screen, player, expected).scrubbing);
		REQUIRE(player.load(gopsOf(clip)));
		player.releaseScrub(ScrubHolder::Hotkeys, ScrubDirection::Forward);
		player.tick(kTick);
		CHECK_FALSE(player.state().scrubbing);
	}

	SECTION("letting go of a scrub is never dropped, past all the controls a tick takes")
	{
		player.holdScrub(ScrubHolder::Hotkeys, ScrubDirection::Forward);
		player.holdScrub(ScrubHolder::Dock, ScrubDirection::Backward);
		CHECK(checkTick(screen, player, expected).scrubbing);
		// A tick takes 64 controls; what comes after them is dropped but for a release.
		for (int seek = 0; seek < 64; ++seek) {
			player.seek(expected[starts[1]].time);
		}
		// A key pressed again and again meanwhile leaves room for the others' releases.
		for (int press = 0; press < 8; ++press) {
			player.releaseScrub(ScrubHolder::Hotkeys, ScrubDirection::Forward);
			player.holdScrub(ScrubHolder::Hotkeys, ScrubDirection::Forward);
		}
		player.releaseScrub(ScrubHolder::Dock, ScrubDirection::Backward);
		const PlayerState state = checkTick(screen, player, expected);
		CHECK_FALSE(state.scrubbing);
		CHECK(state.frame == starts[1]);

		// A load given after such a release forgets the holds all the same, and the release
		// does not linger for the next hold.
		player.holdScrub(ScrubHolder::Dock, ScrubDirection::Forward);
		CHECK(checkTick(screen, player, expected).scrubbing);
		for (int seek = 0; seek < 64; ++seek) {
			player.seek(expected[starts[1]].time);
		}
		player.releaseScrub(ScrubHolder::Dock, ScrubDirection::Forward);
		REQUIRE(player.load(gopsOf(clip)));
		player.tick(kTick);
		CHECK_FALSE(player.state().scrubbing);
		player.holdScrub(ScrubHolder::Dock, ScrubDirection::Forward);
		player.tick(kTick);
		CHECK(player.state().scrubbing);
	}

	SECTION("reversing turns play around where it is")
	{
		player.seek(expected[starts[1] + 5].time);
		player.play();
		PlayerState state = checkTick(screen, player, expected);
		for (int tick = 0; tick < 6; ++tick) {
			state = checkTick(screen, player, expected);
		}
		const size_t turned = state.frame;
		CHECK(turned > starts[1] + 5);
		player.reverse();
		state = checkTick(screen, player, expected);
		CHECK(state.rate == -1000);
		CHECK(state.playing);
		size_t previous = state.frame;
		for (int tick = 0; tick < 30; ++tick) {
			state = checkTick(screen, player, expected);
			CHECK(state.frame <= previous);
			previous = state.frame;
		}
		CHECK(state.frame < starts[1]);
	}

	SECTION("pausing holds the frame, and toggling resumes it")
	{
		player.play();
		PlayerState state = checkTick(screen, player, expected);
		for (int tick = 0; tick < 5; ++tick) {
			state = checkTick(screen, player, expected);
		}
		player.pause();
		const PlayerState held = checkTick(screen, player, expected);
		for (int tick = 0; tick < 10; ++tick) {
			state = checkTick(screen, player, expected);
			CHECK(state.position == held.position);
			CHECK_FALSE(state.playing);
		}
		// Play resumes from the tick after the one that applies it.
		player.togglePause();
		state = checkTick(screen, player, expected);
		CHECK(state.playing);
		CHECK(state.position == held.position);
		for (int tick = 0; tick < 3; ++tick) {
			state = checkTick(screen, player, expected);
		}
		CHECK(state.position > held.position);
		CHECK(state.frame > held.frame);
		player.togglePause();
		state = checkTick(screen, player, expected);
		CHECK_FALSE(state.playing);
		// Zero is not a speed: it pauses and keeps the one there was.
		player.play();
		player.setRate(0);
		state = checkTick(screen, player, expected);
		CHECK_FALSE(state.playing);
		CHECK(state.rate == 1000);
	}
}

TEST_CASE_METHOD(ObsFixture, "the replay player's speed presets keep the direction and the play state", "[obs][player]")
{
	const Clip clip = captureClip(3);
	REQUIRE(clip.gops().size() >= 3);
	const std::vector<ExpectedFrame> expected = expectedFrames(clip);

	Screen screen;
	ReplayPlayer player(makeDecoder);
	REQUIRE(player.load(gopsOf(clip)));
	checkTick(screen, player, expected, 0ns);

	// Each control on its own tick, while playing forward from the start.
	player.play();
	auto rateAfter = [&](void (ReplayPlayer::*control)()) {
		(player.*control)();
		const PlayerState state = checkTick(screen, player, expected);
		CHECK(state.playing);
		return state.rate;
	};
	CHECK(rateAfter(&ReplayPlayer::faster) == 2000);
	CHECK(rateAfter(&ReplayPlayer::faster) == 2000);
	player.seek(expected.front().time);
	for (const int32_t rate : {1000, 750, 500, 250, 250}) {
		CHECK(rateAfter(&ReplayPlayer::slower) == rate);
	}
	CHECK(rateAfter(&ReplayPlayer::normalSpeed) == 1000);

	// Backwards from the end, the same ladder with the sign kept.
	player.seek(expected.back().time);
	player.reverse();
	for (const int32_t rate : {-2000, -2000}) {
		CHECK(rateAfter(&ReplayPlayer::faster) == rate);
	}
	player.seek(expected.back().time);
	for (const int32_t rate : {-1000, -750, -500, -250, -250}) {
		CHECK(rateAfter(&ReplayPlayer::slower) == rate);
	}
	CHECK(rateAfter(&ReplayPlayer::normalSpeed) == -1000);

	// Paused, the speed changes and the frame stays.
	player.pause();
	const PlayerState held = checkTick(screen, player, expected);
	player.faster();
	PlayerState state = checkTick(screen, player, expected);
	CHECK_FALSE(state.playing);
	CHECK(state.rate == -2000);
	CHECK(state.position == held.position);

	// From speeds set off the ladder, and several controls in one tick, in order.
	struct Case {
		int32_t from;
		void (ReplayPlayer::*control)();
		int32_t to;
	};
	for (const Case &step :
	     {Case{600, &ReplayPlayer::faster, 750}, Case{600, &ReplayPlayer::slower, 500},
	      Case{-600, &ReplayPlayer::faster, -750}, Case{4000, &ReplayPlayer::faster, 4000},
	      Case{4000, &ReplayPlayer::slower, 2000}, Case{100, &ReplayPlayer::slower, 100},
	      Case{100, &ReplayPlayer::faster, 250}, Case{-3000, &ReplayPlayer::normalSpeed, -1000}}) {
		CAPTURE(step.from);
		player.setRate(step.from);
		(player.*step.control)();
		CHECK(checkTick(screen, player, expected).rate == step.to);
	}
	player.setRate(250);
	player.faster();
	player.faster();
	player.slower();
	player.faster();
	CHECK(checkTick(screen, player, expected).rate == 750);
}

TEST_CASE_METHOD(ObsFixture, "a replay player shows nothing of the clip before at the speed it had", "[obs][player]")
{
	const Clip clip = captureClip(4);
	REQUIRE(clip.gops().size() >= 4);
	const std::vector<ExpectedFrame> expected = expectedFrames(clip);
	const Clip later({clip.gops().begin() + 2, clip.gops().end()}, Nanoseconds::min(), Nanoseconds::max());
	const std::vector<ExpectedFrame> laterExpected = expectedFrames(later);
	REQUIRE(laterExpected.front().number != expected.front().number);

	Screen screen;
	ReplayPlayer player(makeDecoder);
	REQUIRE(player.load(gopsOf(clip)));
	checkTick(screen, player, expected, 0ns);
	player.setRate(-2000);
	player.play();
	checkTick(screen, player, expected);
	player.step(3);
	checkTick(screen, player, expected);

	// A picture of the clip before is decoded and waiting when the next clip loads.
	// Controls before the load apply to the clip before; the speed stays, forward.
	player.step(1);
	player.tick(kTick);
	Screen::decodeAll(player);
	player.step(5);
	player.setRate(-500);
	REQUIRE(player.load(gopsOf(later)));
	player.tick(kTick);
	PlayerState state = player.state();
	CHECK(state.frame == 0);
	CHECK(state.frames == laterExpected.size());
	CHECK(state.rate == 500);
	CHECK_FALSE(state.playing);
	CHECK_FALSE(state.drawn);
	CHECK_FALSE(screen.draw(player).drawn);
	CHECK_FALSE(player.state().drawn);

	Screen::decodeAll(player);
	const Shown shown = screen.draw(player);
	CHECK(shown.drawn);
	CHECK(shown.number == laterExpected.front().number);
	CHECK(player.state().drawn == size_t{0});

	// Controls after a load apply to the new clip.
	REQUIRE(player.load(gopsOf(clip)));
	player.step(2);
	state = checkTick(screen, player, expected);
	CHECK(state.frame == 2);

	// Nothing to show: no frames, nothing drawn, and nothing asked of the decoder.
	REQUIRE(player.load(nullptr));
	player.play();
	player.tick(kTick);
	Screen::decodeAll(player);
	state = player.state();
	CHECK_FALSE(state.loaded);
	CHECK(state.frames == 0);
	CHECK_FALSE(screen.draw(player).drawn);
}

TEST_CASE_METHOD(ObsFixture, "a seek from the start given with a load lands in the new clip", "[obs][player]")
{
	const Clip clip = captureClip(4);
	REQUIRE(clip.gops().size() >= 4);
	const std::vector<ExpectedFrame> expected = expectedFrames(clip);
	const Clip later({clip.gops().begin() + 2, clip.gops().end()}, Nanoseconds::min(), Nanoseconds::max());
	const std::vector<ExpectedFrame> laterExpected = expectedFrames(later);
	REQUIRE(laterExpected.size() > 3);
	REQUIRE(laterExpected.front().time > expected.front().time);

	ReplayPlayer player(makeDecoder);
	REQUIRE(player.load(gopsOf(clip)));
	player.tick(kTick);
	CHECK(player.state().start == expected.front().time);

	// state() still describes the clip before, whose start is earlier.
	REQUIRE(player.load(gopsOf(later)));
	player.seekFromStart(laterExpected[3].time - laterExpected.front().time);
	player.tick(kTick);
	PlayerState state = player.state();
	CHECK(state.start == laterExpected.front().time);
	CHECK(state.frame == 3);
	CHECK(state.position == laterExpected[3].time);

	// Past either end it stops there, as seek() does.
	player.seekFromStart(-std::chrono::seconds(5));
	player.tick(kTick);
	CHECK(player.state().frame == 0);
	player.seekFromStart(Nanoseconds::max());
	player.tick(kTick);
	CHECK(player.state().frame == laterExpected.size() - 1);

	// With nothing loaded there is nothing to move.
	REQUIRE(player.load(nullptr));
	player.seekFromStart(std::chrono::seconds(1));
	player.tick(kTick);
	CHECK_FALSE(player.state().loaded);
	CHECK(player.state().position.count() == 0);
}

TEST_CASE_METHOD(ObsFixture, "a seek for one clip never moves another", "[obs][player]")
{
	const Clip clip = captureClip(4);
	const std::vector<ExpectedFrame> expected = expectedFrames(clip);
	REQUIRE(expected.size() > 30);
	auto fromStart = [&](size_t frame) {
		return expected[frame].time - expected.front().time;
	};

	ReplayPlayer player(makeDecoder);
	const uint64_t first = player.load(gopsOf(clip));
	player.tick(kTick);
	player.seekFromStart(fromStart(10), first);
	player.tick(0ns);
	REQUIRE(player.state().frame == 10);

	// state() goes on giving the first clip's number until the tick.
	const uint64_t second = player.load(gopsOf(clip));
	REQUIRE(player.state().clip == first);
	player.seekFromStart(fromStart(20), first);
	player.tick(0ns);
	CHECK(player.state().clip == second);
	CHECK(player.state().frame == 0);

	// Nor does it take the place of a seek given for the clip loaded last.
	player.seekFromStart(fromStart(30), second);
	player.seekFromStart(fromStart(20), first);
	player.tick(0ns);
	CHECK(player.state().frame == 30);
}

TEST_CASE_METHOD(ObsFixture, "a replay player keeps the last of the seeks given between two ticks", "[obs][player]")
{
	const Clip clip = captureClip(4);
	REQUIRE(clip.gops().size() >= 4);
	const std::vector<ExpectedFrame> expected = expectedFrames(clip);
	REQUIRE(expected.size() > 41);
	auto fromStart = [&](size_t frame) {
		return expected[frame].time - expected.front().time;
	};

	ReplayPlayer player(makeDecoder);
	REQUIRE(player.load(gopsOf(clip)));
	player.tick(kTick);
	const LogCounter ignored("A replay player ignored a control");

	SECTION("a drag longer than the queue leaves room for what follows it")
	{
		const AllocationCounter counter;
		for (size_t i = 1; i <= 70; ++i) {
			player.seekFromStart(fromStart(i / 2));
		}
		player.play();
		CHECK(counter.count() == 0);
		player.tick(0ns);
		const PlayerState state = player.state();
		CHECK(state.frame == 35);
		CHECK(state.playing);
		CHECK(ignored.lines == 0);
	}

	SECTION("a seek after another control keeps that control and the seek before it")
	{
		player.play();
		player.tick(0ns);
		player.seekFromStart(fromStart(10));
		player.step(1);
		player.seekFromStart(fromStart(30));
		player.tick(0ns);
		const PlayerState state = player.state();
		CHECK(state.frame == 30);
		// The step paused it.
		CHECK_FALSE(state.playing);

		player.seekFromStart(fromStart(10));
		player.step(1);
		player.tick(0ns);
		CHECK(player.state().frame == 11);
	}

	SECTION("a seek after a load does not go to the clip before it")
	{
		player.seekFromStart(fromStart(10));
		const uint64_t loaded = player.load(gopsOf(clip));
		REQUIRE(loaded != 0);
		player.seekFromStart(fromStart(30));
		player.seekFromStart(fromStart(40));
		player.tick(0ns);
		const PlayerState state = player.state();
		CHECK(state.clip == loaded);
		CHECK(state.frame == 40);
	}

	SECTION("a full queue still takes a seek after a seek, and says once what it drops")
	{
		for (int i = 0; i < 63; ++i) {
			player.play();
		}
		player.seekFromStart(fromStart(10));
		player.seekFromStart(fromStart(30));
		CHECK(ignored.lines == 0);
		player.pause();
		player.pause();
		CHECK(ignored.lines == 1);
		player.tick(0ns);
		PlayerState state = player.state();
		CHECK(state.frame == 30);
		CHECK(state.playing);

		// Once a tick took them there is room again, and a queue that fills again soon
		// after is not said again.
		player.pause();
		player.tick(0ns);
		CHECK_FALSE(player.state().playing);
		for (int i = 0; i < 70; ++i) {
			player.play();
		}
		CHECK(ignored.lines == 1);
	}

	SECTION("a drag that fills the queue leaves a hold and its release their places")
	{
		player.holdScrub(ScrubHolder::Dock, ScrubDirection::Forward);
		for (int i = 0; i < 62; ++i) {
			player.play();
		}
		player.seekFromStart(fromStart(10));
		player.seekFromStart(fromStart(30));
		player.releaseScrub(ScrubHolder::Dock, ScrubDirection::Forward);
		// Nothing is left to let go of, so nothing was ignored.
		player.releaseScrub(ScrubHolder::Dock, ScrubDirection::Forward);
		CHECK(ignored.lines == 0);
		player.seekFromStart(fromStart(20));
		CHECK(ignored.lines == 1);
		player.tick(0ns);
		const PlayerState state = player.state();
		CHECK_FALSE(state.scrubbing);
		CHECK(state.playing);
		CHECK(state.frame == 30);
	}
}

TEST_CASE_METHOD(ObsFixture, "a replay player says when its clip played forward to the end", "[obs][player]")
{
	const Clip clip = captureClip(2);
	constexpr Nanoseconds kLong = 1min;

	ReplayPlayer player(makeDecoder);
	const uint64_t first = player.load(gopsOf(clip));
	REQUIRE(first != 0);
	player.play();
	player.tick(kTick);
	PlayerState state = player.state();
	CHECK(state.clip == first);
	CHECK(state.playing);
	CHECK_FALSE(state.ended);

	player.tick(kLong);
	state = player.state();
	REQUIRE(state.frames > 2);
	CHECK(state.frame == state.frames - 1);
	CHECK_FALSE(state.playing);
	CHECK(state.ended);

	// A change of speed leaves it there; a step away, or back onto the last frame, is
	// someone at the controls.
	player.faster();
	player.tick(kTick);
	CHECK(player.state().ended);
	player.step(-1);
	player.tick(kTick);
	CHECK_FALSE(player.state().ended);
	player.step(1);
	player.tick(kTick);
	state = player.state();
	CHECK(state.frame == state.frames - 1);
	CHECK_FALSE(state.ended);

	// Played again it starts over, and ends again.
	player.play();
	player.tick(kTick);
	state = player.state();
	CHECK(state.playing);
	CHECK(state.frame < state.frames - 1);
	CHECK_FALSE(state.ended);
	player.tick(kLong);
	CHECK(player.state().ended);

	// Backwards to the first frame, or scrubbing to the last, is not an end. Controls
	// apply after the playhead moves, so a tick of no time applies them first.
	player.reverse();
	player.play();
	player.tick(0ns);
	player.tick(kLong);
	state = player.state();
	CHECK(state.frame == 0);
	CHECK_FALSE(state.playing);
	CHECK_FALSE(state.ended);
	player.holdScrub(ScrubHolder::Hotkeys, ScrubDirection::Forward);
	player.tick(0ns);
	player.tick(kLong);
	player.releaseScrub(ScrubHolder::Hotkeys, ScrubDirection::Forward);
	player.tick(kTick);
	state = player.state();
	CHECK(state.frame == state.frames - 1);
	CHECK_FALSE(state.ended);

	// Scrubbing while it plays and letting go plays on to the end.
	player.setRate(1000);
	player.play();
	player.holdScrub(ScrubHolder::Hotkeys, ScrubDirection::Backward);
	player.tick(0ns);
	player.tick(kTick);
	player.releaseScrub(ScrubHolder::Hotkeys, ScrubDirection::Backward);
	player.tick(0ns);
	CHECK_FALSE(player.state().ended);
	player.tick(kLong);
	CHECK(player.state().ended);

	// The next clip has its own number, which the state gives once a tick takes the clip
	// in, and has not ended; neither has a load of nothing.
	const uint64_t second = player.load(gopsOf(clip));
	CHECK(second > first);
	CHECK(player.state().clip == first);
	player.tick(kTick);
	state = player.state();
	CHECK(state.clip == second);
	CHECK_FALSE(state.ended);
	const uint64_t nothing = player.load(nullptr);
	CHECK(nothing > second);
	player.play();
	player.tick(kLong);
	state = player.state();
	CHECK(state.clip == nothing);
	CHECK_FALSE(state.ended);
}

TEST_CASE_METHOD(ObsFixture, "a replay player without a decoder keeps its playhead and tries again at the next load",
		 "[obs][player]")
{
	const Clip clip = captureClip(2);
	const std::vector<ExpectedFrame> expected = expectedFrames(clip);

	Screen screen;
	for (const bool throws : {false, true}) {
		CAPTURE(throws);
		int calls = 0;
		ReplayPlayer player([&](bool onGpu) -> std::unique_ptr<PictureDecoder> {
			if (++calls == 1) {
				if (throws) {
					throw std::runtime_error("no decoder");
				}
				return nullptr;
			}
			return makeDecoder(onGpu);
		});
		REQUIRE(player.load(gopsOf(clip)));
		player.step(3);
		Shown shown = screen.frame(player);
		const PlayerState state = player.state();
		CHECK(calls == 1);
		CHECK(state.loaded);
		CHECK(state.frame == 3);
		CHECK_FALSE(shown.drawn);
		CHECK_FALSE(state.drawn);
		// A request that failed is not tried again on every tick.
		shown = screen.frame(player);
		CHECK_FALSE(shown.drawn);
		CHECK(calls == 1);

		REQUIRE(player.load(gopsOf(clip)));
		checkTick(screen, player, expected, 0ns);
		CHECK(calls == 2);
		player.step(3);
		checkTick(screen, player, expected);
	}
}

TEST_CASE_METHOD(ObsFixture, "a replay player out of memory shows nothing wrong and recovers at the next load",
		 "[obs][player]")
{
	if (!tapeloop::test::kAllocationFailures) {
		SKIP("allocations cannot be made to fail in this build");
	}
	const Clip clip = captureClip(2);
	const std::vector<ExpectedFrame> expected = expectedFrames(clip);
	Screen screen;

	int recovered = 0;
	for (size_t skip = 0;; ++skip) {
		CAPTURE(skip);
		ReplayPlayer player(makeDecoder, {}, nullptr, handClock());
		REQUIRE(player.load(gopsOf(clip)));
		player.tick(0ns);
		bool triggered = false;
		{
			// Nothing of the test's own may allocate in here.
			const AllocationFailure failure(skip);
			for (int pass = 0; pass < 3 && player.decodeNext(); ++pass) {
			}
			triggered = failure.triggered();
		}
		CHECK_FALSE(player.decodeNext());
		const Shown shown = screen.draw(player);
		if (shown.drawn) {
			CHECK(shown.number == expected.front().number);
		}

		// With memory back, a frame that ran out of it shows without another load, but a
		// clip the player could not take does not.
		testTime += kGopRetryInterval;
		Screen::decodeAll(player);
		const Shown later = screen.draw(player);
		if (later.drawn) {
			CHECK(later.number == expected.front().number);
			recovered += shown.drawn ? 0 : 1;
		} else {
			CHECK_FALSE(shown.drawn);
		}

		REQUIRE(player.load(gopsOf(clip)));
		checkTick(screen, player, expected, 0ns);
		player.step(1);
		checkTick(screen, player, expected);
		if (!triggered) {
			break;
		}
	}
	CHECK(recovered > 0);
}

TEST_CASE_METHOD(ObsFixture, "a paused replay player shows its frame once the frame can be read", "[obs][player]")
{
	const Clip clip = captureClip(4);
	REQUIRE(clip.gops().size() >= 4);
	const std::vector<ExpectedFrame> expected = expectedFrames(clip);
	const std::vector<size_t> starts = gopStarts(clip, expected);
	Screen screen;
	LogCounter said("[tapeloop] %s: %s");
	ReadMeter meter;
	ReplayPlayer player(makeDecoder, {}, nullptr, handClock());

	meter.gone = true;
	REQUIRE(player.load(std::make_unique<MeteredGops>(clip, meter)));
	player.tick(0ns);
	CHECK(player.decodeNext());
	// Asked again once in each interval, by no control and no tick.
	CHECK_FALSE(player.decodeNext());
	testTime += kGopRetryInterval - 1ns;
	CHECK_FALSE(player.decodeNext());
	CHECK(meter.reads == 1);
	testTime += 1ns;
	CHECK(player.decodeNext());
	CHECK_FALSE(player.decodeNext());
	CHECK(meter.reads == 2);
	CHECK_FALSE(screen.draw(player).drawn);
	meter.gone = false;
	testTime += kGopRetryInterval;
	CHECK(player.decodeNext());
	CHECK(screen.draw(player).number == expected.front().number);
	testTime += 10s;
	CHECK_FALSE(player.decodeNext());

	// Stepped into a GOP that cannot be read, it keeps the picture before until it can.
	player.seek(expected[starts[1] - 1].time);
	checkTick(screen, player, expected);
	meter.gone = true;
	player.step(1);
	CHECK(screen.frame(player).number == expected[starts[1] - 1].number);
	CHECK(player.state().frame == starts[1]);
	meter.gone = false;
	testTime += kGopRetryInterval;
	Screen::decodeAll(player);
	CHECK(screen.draw(player).number == expected[starts[1]].number);
	CHECK(player.state().drawn == starts[1]);
	CHECK(said.lines == 1);

	// A damaged one is not asked for again, and is said although the other was just now.
	CHECK(said.lastHolds("cannot be read"));
	meter.damaged = true;
	player.seek(expected[starts[2]].time);
	CHECK(screen.frame(player).number == expected[starts[1]].number);
	const int reads = meter.reads;
	testTime += 10s;
	CHECK_FALSE(player.decodeNext());
	CHECK(meter.reads == reads);
	CHECK(said.lines == 2);
	CHECK(said.lastHolds("is damaged"));
}

TEST_CASE_METHOD(ObsFixture, "a replay that is never saved is said to be so in the log", "[obs][player]")
{
	const Clip clip = captureClip(2);
	tapeloop::StoredSource source;
	source.key = "a";
	source.in = clip.in();
	source.out = clip.out();
	for (const auto &gop : clip.gops()) {
		tapeloop::StoredGop stored;
		stored.packetCount = static_cast<uint32_t>(gop->packets().size());
		source.gops.push_back(stored);
		for (const tapeloop::PacketRecord &packet : gop->packets()) {
			source.frameTimes.push_back(packet.time);
		}
	}
	Screen screen;
	LogCounter said("[tapeloop] %s: %s");
	ReplayPlayer player(makeDecoder, {}, nullptr, handClock());
	REQUIRE(player.load(std::make_unique<tapeloop::StoredGops>(std::make_shared<tapeloop::ReplayFiles>(), source,
								   std::vector<std::weak_ptr<const tapeloop::Gop>>{})));
	CHECK_FALSE(screen.frame(player, 0ns).drawn);
	CHECK(said.lines == 1);
	CHECK(said.lastHolds("it has no files yet"));
	while (testTime < 10s) {
		testTime += kGopRetryInterval;
		Screen::decodeAll(player);
	}
	CHECK(said.lines == 2);
	CHECK(said.lastHolds("it was never saved"));
}

namespace {

// Decodes, but answers that it ran out of memory as often as told.
class StarvedDecoder final : public PictureDecoder {
public:
	explicit StarvedDecoder(int &failures) : failures_(failures) {}

	DecodeStatus open(VideoCodec codec, std::span<const uint8_t> config) noexcept override
	{
		return decoder_.open(codec, config);
	}
	DecodeStatus send(std::span<const uint8_t> data, int64_t pts, int64_t dts) noexcept override
	{
		return decoder_.send(data, pts, dts);
	}
	DecodeStatus receive(DecodedFrame &frame) noexcept override
	{
		if (failures_ > 0) {
			--failures_;
			return DecodeStatus::OutOfMemory;
		}
		return decoder_.receive(frame);
	}
	DecodeStatus flush() noexcept override { return decoder_.flush(); }
	void reset() noexcept override { decoder_.reset(); }
	void release(const DecodedFrame &frame) noexcept override { decoder_.release(frame); }
	void close() noexcept override { decoder_.close(); }
	std::optional<Picture> picture(const DecodedFrame &frame) const noexcept override
	{
		return decoder_.picture(frame);
	}

private:
	int &failures_;
	FFmpegDecoder decoder_;
};

} // namespace

TEST_CASE_METHOD(ObsFixture, "a paused replay player shows its frame once its decoder has memory", "[obs][player]")
{
	// The last GOP may hold a frame or two only.
	const Clip clip = captureClip(5);
	const std::vector<ExpectedFrame> expected = expectedFrames(clip);
	const std::vector<size_t> starts = gopStarts(clip, expected);
	Screen screen;
	int failures = 0;
	ReplayPlayer player([&](bool) { return std::make_unique<StarvedDecoder>(failures); }, {}, nullptr, handClock());
	REQUIRE(player.load(gopsOf(clip)));
	player.reverse();
	player.pause();
	player.seek(expected[starts[0]].time);
	checkTick(screen, player, expected, 0ns);

	// Ten seconds paused at 60 Hz with a decoder that never has any. In reverse, where
	// the GOP before is still to be decoded ahead, which has to wait as well.
	constexpr int kMany = 1000;
	failures = kMany;
	player.seek(expected[starts[2] + 3].time);
	for (int tick = 0; tick < 600; ++tick) {
		CHECK(screen.frame(player).number == expected[starts[0]].number);
		testTime += kTick;
	}
	CHECK(kMany - failures >= 30);
	CHECK(kMany - failures <= testTime / kGopRetryInterval + 1);

	failures = 0;
	testTime += kGopRetryInterval;
	Screen::decodeAll(player);
	CHECK(screen.draw(player).number == expected[starts[2] + 3].number);
	testTime += 10s;
	CHECK_FALSE(player.decodeNext());
}

TEST_CASE_METHOD(ObsFixture, "a replay player shows GOPs in memory at once while others cannot be read",
		 "[obs][player]")
{
	const Clip clip = captureClip(4);
	const std::vector<ExpectedFrame> expected = expectedFrames(clip);
	const std::vector<size_t> starts = gopStarts(clip, expected);
	Screen screen;
	ReadMeter meter;
	ReplayPlayer player(makeDecoder, {}, nullptr, handClock());
	meter.gone = true;
	REQUIRE(player.load(std::make_unique<MeteredGops>(clip, meter)));
	CHECK_FALSE(screen.frame(player, 0ns).drawn);
	player.seek(expected[starts[0]].time);
	CHECK_FALSE(screen.frame(player, 0ns).drawn);
	meter.gone = false;
	player.seek(expected[starts[1]].time);
	CHECK_FALSE(screen.frame(player, 0ns).drawn);
	meter.inMemory = true;
	player.seek(expected[starts[2]].time);
	CHECK(screen.frame(player, 0ns).number == expected[starts[2]].number);
}

TEST_CASE_METHOD(ObsFixture, "a replay player asks again for a frame on its own thread", "[obs][player]")
{
	const Clip clip = captureClip(1);
	const std::vector<ExpectedFrame> expected = expectedFrames(clip);
	Screen screen;
	ReadMeter meter;
	meter.gone = true;
	static std::atomic<int> looks;
	looks = 0;
	const Clock clock = []() noexcept {
		++looks;
		return tapeloop::steadyTime();
	};
	ReplayPlayer player(makeDecoder, {}, nullptr, clock);
	REQUIRE(player.start());
	const auto began = std::chrono::steady_clock::now();
	REQUIRE(player.load(std::make_unique<MeteredGops>(clip, meter)));
	player.tick(0ns);
	REQUIRE(waitFor([&] { return meter.reads >= 3; }, 10s));
	const int reads = meter.reads;
	CHECK(reads <= (std::chrono::steady_clock::now() - began) / kGopRetryInterval + 1);
	// It sleeps in between: a wait that does not looks at the clock without end.
	CHECK(looks <= 20 * (reads + 1));
	meter.gone = false;
	REQUIRE(waitFor([&] { return screen.draw(player, false).drawn; }, 10s));
	CHECK(screen.draw(player).number == expected.front().number);
	// It also stops while it waits to ask again.
	meter.gone = true;
	REQUIRE(player.load(std::make_unique<MeteredGops>(clip, meter)));
	player.stop();
}

TEST_CASE_METHOD(ObsFixture, "steady replay playback allocates nothing per frame", "[obs][player]")
{
	if (!tapeloop::test::kAllocationHooks) {
		SKIP("allocations cannot be counted in this build");
	}
	const Clip clip = captureClip(4);
	REQUIRE(clip.gops().size() >= 4);
	const std::vector<ExpectedFrame> expected = expectedFrames(clip);
	const std::vector<size_t> starts = gopStarts(clip, expected);

	Screen screen;
	for (const bool onGpu : {false, true}) {
		CAPTURE(onGpu);
		FakeGpuPictures gpu;
		GpuMeter meter;
		meter.onGpu = onGpu;
		ReplayPlayer player(GpuDecoder::factory(meter), {}, &gpu);
		REQUIRE(player.load(gopsOf(clip)));
		showFirst(screen, player, expected, onGpu);

		// Ticks the way the source does, counting what the player allocates and timing
		// what it decodes.
		size_t allocations = 0;
		std::chrono::steady_clock::duration decoding{};
		size_t decodes = 0;
		auto run = [&](int count) {
			for (int tick = 0; tick < count; ++tick) {
				{
					const AllocationCounter counter;
					player.tick(kTick);
					const auto started = std::chrono::steady_clock::now();
					while (player.decodeNext()) {
						++decodes;
					}
					decoding += std::chrono::steady_clock::now() - started;
					allocations += counter.count();
				}
				REQUIRE(screen.draw(player, false, &allocations).drawn);
				REQUIRE(player.state().drawn == player.state().frame);
			}
		};
		auto workout = [&] {
			player.setRate(1000);
			player.seek(expected.front().time);
			player.play();
			run(static_cast<int>(expected.size()) * 2);
			player.setRate(-1000);
			player.play();
			run(static_cast<int>(expected.size()) * 2);
			player.setRate(2000);
			player.play();
			run(static_cast<int>(expected.size()));
			player.seek(expected[starts[2]].time);
			player.holdScrub(ScrubHolder::Hotkeys, ScrubDirection::Backward);
			run(60);
			player.holdScrub(ScrubHolder::Hotkeys, ScrubDirection::Forward);
			run(60);
			player.releaseScrub(ScrubHolder::Hotkeys, ScrubDirection::Backward);
			player.releaseScrub(ScrubHolder::Hotkeys, ScrubDirection::Forward);
			player.pause();
			for (int step = 0; step < 10; ++step) {
				player.step(step % 2 == 0 ? -3 : 1);
				run(1);
			}
		};

		// The first pass sizes the planner's and the player's buffers and the textures.
		workout();
		allocations = 0;
		decoding = {};
		decodes = 0;
		workout();
		CHECK(allocations == 0);
		CHECK(gpu.prepares == (onGpu ? 1 : 0));
		// A baseline; the planner's cache serves some of these frames.
		const double milliseconds = std::chrono::duration<double, std::milli>(decoding).count();
		std::printf("[player] %zu frames of 320x180 H.264 decoded and %s in %.1f ms, %.3f ms each\n", decodes,
			    onGpu ? "published" : "copied", milliseconds, milliseconds / static_cast<double>(decodes));
	}
}

TEST_CASE_METHOD(ObsFixture, "a replay player decodes on its own thread once started", "[obs][player]")
{
	const Clip clip = captureClip(4);
	REQUIRE(clip.gops().size() >= 4);
	const std::vector<ExpectedFrame> expected = expectedFrames(clip);
	const std::vector<size_t> starts = gopStarts(clip, expected);

	Screen screen;
	for (const auto &[onGpu, refused] : {std::pair{false, false}, std::pair{true, false}, std::pair{true, true}}) {
		CAPTURE(onGpu, refused);
		FakeGpuPictures gpu;
		gpu.refuse = refused ? DecodeFallback::TexturesFailed : DecodeFallback::None;
		GpuMeter meter;
		ReplayPlayer player(onGpu ? GpuDecoder::factory(meter) : ReplayPlayer::DecoderFactory(makeDecoder), {},
				    onGpu ? &gpu : nullptr);
		REQUIRE(player.start());
		REQUIRE(player.start());
		REQUIRE(player.load(gopsOf(clip)));

		// The picture follows the playhead when it is ready; each tick waits for it here.
		auto settle = [&](Nanoseconds elapsed) {
			player.tick(elapsed);
			REQUIRE(waitFor(
				[&] {
					const bool drawn = screen.draw(player, false).drawn;
					const PlayerState state = player.state();
					return drawn && state.drawn == state.frame;
				},
				10s));
			const PlayerState state = player.state();
			CAPTURE(state.frame);
			CHECK(screen.draw(player).number == expected[state.frame].number);
			return state;
		};
		settle(0ns);
		player.seek(expected[starts[1] - 3].time);
		player.play();
		PlayerState state = settle(kTick);
		for (int tick = 0; tick < 20; ++tick) {
			state = settle(kTick);
		}
		CHECK(state.frame > starts[1]);

		// After a device rebuild the frame comes back with nothing else asking for it.
		player.pause();
		state = settle(kTick);
		gpu.rebuild();
		CHECK(settle(0ns).frame == state.frame);
		player.play();

		player.reverse();
		for (int tick = 0; tick < 30; ++tick) {
			state = settle(kTick);
		}
		CHECK(state.frame < starts[1]);

		// A clip loaded with the picture held leaves no render() empty, whenever the
		// decoder gets to it.
		for (int load = 0; load < 10; ++load) {
			const uint64_t number = player.load(gopsOf(clip), UntilReady::HoldPicture);
			REQUIRE(number != 0);
			player.play();
			int empty = 0;
			REQUIRE(waitFor(
				[&] {
					player.tick(kTick);
					empty += screen.draw(player, false).drawn ? 0 : 1;
					state = player.state();
					return state.clip == number && state.drawn.has_value();
				},
				10s));
			CHECK(empty == 0);
		}

		// Ticks that do not wait leave the decoder behind; the player keeps up with the
		// latest frame and stops cleanly in the middle of it.
		player.setRate(4000);
		for (int tick = 0; tick < 30; ++tick) {
			player.tick(kTick);
			screen.draw(player, false);
		}
		player.stop();
		CHECK_FALSE(player.decodeNext());
		CHECK_FALSE(player.start());
		if (onGpu) {
			CHECK(meter.gpuDecoders == 1);
			CHECK(meter.memoryDecoders == (refused ? 1 : 0));
			CHECK(gpu.prepares == 1);
		}
		// The playhead still answers, with nothing decoded for it.
		const size_t at = player.state().frame;
		REQUIRE(at > 0);
		player.step(-1);
		player.tick(kTick);
		CHECK(player.state().frame == at - 1);
	}
}

TEST_CASE_METHOD(ObsFixture, "a replay player shows pictures decoded on the GPU where its playhead is", "[obs][player]")
{
	const Clip clip = captureClip(4);
	REQUIRE(clip.gops().size() >= 4);
	const std::vector<ExpectedFrame> expected = expectedFrames(clip);
	const std::vector<size_t> starts = gopStarts(clip, expected);

	Screen screen;
	FakeGpuPictures gpu;
	GpuMeter meter;
	ReplayPlayer player(GpuDecoder::factory(meter), {}, &gpu);
	REQUIRE(player.load(gopsOf(clip)));
	showFirst(screen, player, expected, true);

	const size_t last = starts[1] + 2;
	for (size_t frame = 1; frame <= last; ++frame) {
		player.step(1);
		CHECK(checkTick(screen, player, expected).frame == frame);
	}
	for (size_t frame = last; frame-- > 0;) {
		player.step(-1);
		CHECK(checkTick(screen, player, expected).frame == frame);
	}

	size_t stride = 37;
	while (expected.size() % stride == 0) {
		++stride;
	}
	for (size_t i = 0; i < expected.size(); ++i) {
		const size_t frame = i * stride % expected.size();
		player.seek(expected[frame].time);
		CHECK(checkTick(screen, player, expected).frame == frame);
	}

	for (const int32_t rate : {2000, -2000}) {
		CAPTURE(rate);
		player.setRate(rate);
		player.seek(expected[rate > 0 ? starts[1] - 4 : starts[1] + 3].time);
		player.play();
		PlayerState state = checkTick(screen, player, expected);
		bool crossed = false;
		for (int tick = 0; tick < 60 && state.playing; ++tick) {
			state = checkTick(screen, player, expected);
			crossed = crossed || (rate > 0 ? state.frame >= starts[1] : state.frame < starts[1]);
		}
		CHECK(crossed);
	}
	CHECK(gpu.prepares == 1);
	CHECK(gpu.publishes >= expected.size());

	// A picture of another size takes one render more, for the GpuPictures to be
	// prepared for it; the one of the size before stays on screen meanwhile.
	player.pause();
	player.seek(expected[2].time);
	checkTick(screen, player, expected);
	meter.crop = 2;
	player.step(1);
	player.tick(kTick);
	Screen::decodeAll(player);
	const Shown before = screen.draw(player);
	CHECK(before.drawn);
	CHECK(before.number == expected[2].number);
	PlayerState state = player.state();
	CHECK(state.drawn == size_t{2});
	CHECK(state.width == kClipWidth);
	CHECK(state.height == kClipHeight);
	Screen::decodeAll(player);
	CHECK(screen.draw(player, false).drawn);
	state = player.state();
	CHECK(state.drawn == size_t{3});
	CHECK(state.width == kClipWidth - 2);
	CHECK(state.height == kClipHeight - 2);
	CHECK(gpu.prepares == 2);
}

TEST_CASE_METHOD(ObsFixture, "a replay player does not stretch a picture to a size of another shape", "[obs][player]")
{
	const Clip clip = captureClip(1);
	const std::vector<ExpectedFrame> expected = expectedFrames(clip);
	Screen screen;
	for (const bool onGpu : {false, true}) {
		CAPTURE(onGpu);
		FakeGpuPictures gpu;
		GpuMeter meter;
		ReplayPlayer player(GpuDecoder::factory(meter), {}, onGpu ? &gpu : nullptr);
		REQUIRE(player.load(gopsOf(clip)));
		showFirst(screen, player, expected, onGpu);

		CHECK(screen.covered(player, kClipWidth, kClipHeight) == Area{0, 0, 320, 180});
		CHECK(screen.covered(player, 160, 90) == Area{0, 0, 160, 90});
		// Of the same shape but for the rounding, a little narrow and a little wide.
		CHECK(screen.covered(player, 213, 120) == Area{0, 0, 213, 120});
		CHECK(screen.covered(player, 171, 96) == Area{0, 0, 171, 96});
		CHECK(screen.covered(player, 180, 180) == Area{0, 39, 180, 101});
		CHECK(screen.covered(player, 320, 90) == Area{80, 0, 160, 90});
		CHECK(screen.covered(player, 0, 0) == Area{0, 0, 320, 180});
	}
}

TEST_CASE_METHOD(ObsFixture, "a replay player switches between pictures in memory and on the GPU", "[obs][player]")
{
	const Clip clip = captureClip(3);
	REQUIRE(clip.gops().size() >= 3);
	const std::vector<ExpectedFrame> expected = expectedFrames(clip);
	const std::vector<size_t> starts = gopStarts(clip, expected);

	Screen screen;
	FakeGpuPictures gpu;
	GpuMeter meter;
	ReplayPlayer player(GpuDecoder::factory(meter), {}, &gpu);
	REQUIRE(player.load(gopsOf(clip)));
	showFirst(screen, player, expected, true);

	// Every third picture in memory, the others on the GPU, either way.
	const size_t last = starts[0] + 4;
	REQUIRE(last < starts[1]);
	for (size_t frame = 1; frame <= last; ++frame) {
		meter.onGpu = frame % 3 != 0;
		player.step(1);
		CHECK(checkTick(screen, player, expected).frame == frame);
	}
	for (size_t frame = last; frame-- > 0;) {
		meter.onGpu = frame % 3 != 1;
		player.step(-1);
		CHECK(checkTick(screen, player, expected).frame == frame);
	}
	CHECK(gpu.prepares == 1);

	// Without GpuPictures the decoder is asked for pictures in memory. One on the GPU is
	// not shown, and the playhead goes on.
	std::optional<bool> asked;
	ReplayPlayer blind([&](bool onGpu) -> std::unique_ptr<PictureDecoder> {
		asked = onGpu;
		return std::make_unique<GpuDecoder>(meter, true);
	});
	meter.onGpu = true;
	REQUIRE(blind.load(gopsOf(clip)));
	for (size_t frame = 1; frame <= 3; ++frame) {
		blind.step(1);
		CHECK_FALSE(screen.frame(blind).drawn);
		CHECK_FALSE(blind.state().drawn);
		CHECK(blind.state().frame == frame);
	}
	CHECK(asked == false);
	meter.onGpu = false;
	blind.step(1);
	CHECK(checkTick(screen, blind, expected).frame == 4);
}

TEST_CASE_METHOD(ObsFixture, "a replay player says why its pictures are decoded in memory", "[obs][player]")
{
	const Clip clip = captureClip(2);
	const std::vector<ExpectedFrame> expected = expectedFrames(clip);
	Screen screen;

	// Refused by the GpuPictures: nothing to say until a picture is drawn from memory,
	// and the same from then on.
	for (const DecodeFallback reason : {DecodeFallback::NoSharedTextures, DecodeFallback::TexturesFailed}) {
		CAPTURE(static_cast<int>(reason));
		FakeGpuPictures gpu;
		gpu.refuse = reason;
		GpuMeter meter;
		const LogCounter said("The graphics card did not decode a replay");
		ReplayPlayer player(GpuDecoder::factory(meter), {}, &gpu);
		REQUIRE(player.load(gopsOf(clip)));
		player.tick(0ns);
		Screen::decodeAll(player);
		CHECK_FALSE(screen.draw(player).drawn);
		CHECK(player.state().fallback == DecodeFallback::None);
		Screen::decodeAll(player);
		CHECK(screen.draw(player).drawn);
		CHECK(player.state().fallback == reason);
		REQUIRE(player.load(gopsOf(clip)));
		player.tick(0ns);
		CHECK(player.state().fallback == reason);
		checkTick(screen, player, expected, 0ns);
		CHECK(player.state().fallback == reason);
		CHECK(said.lines == 0);
	}

	// Decoded in memory though asked for on the GPU. It stays through a load, until a
	// picture comes on the GPU.
	{
		FakeGpuPictures gpu;
		GpuMeter meter;
		meter.onGpu = false;
		const LogCounter said("The graphics card did not decode a replay");
		ReplayPlayer player(GpuDecoder::factory(meter), {}, &gpu);
		REQUIRE(player.load(gopsOf(clip)));
		player.tick(0ns);
		CHECK(player.state().fallback == DecodeFallback::None);
		showFirst(screen, player, expected, false);
		CHECK(player.state().fallback == DecodeFallback::NotDecodedOnGpu);
		player.step(1);
		checkTick(screen, player, expected);
		CHECK(said.lines == 1);

		meter.onGpu = true;
		REQUIRE(player.load(gopsOf(clip)));
		player.tick(0ns);
		CHECK_FALSE(screen.draw(player).drawn);
		CHECK(player.state().fallback == DecodeFallback::NotDecodedOnGpu);
		showFirst(screen, player, expected, true);
		CHECK(player.state().fallback == DecodeFallback::None);

		meter.onGpu = false;
		player.step(1);
		checkTick(screen, player, expected);
		CHECK(player.state().fallback == DecodeFallback::NotDecodedOnGpu);
		CHECK(said.lines == 1);
	}

	// The same where the GpuPictures can take none, which is then the reason: the graphics
	// card was not asked.
	{
		FakeGpuPictures gpu;
		gpu.refuseFromTheStart(DecodeFallback::NoSharedTextures);
		GpuMeter meter;
		meter.onGpu = false;
		const LogCounter blamed("The graphics card did not decode a replay");
		const LogCounter said("cannot share pictures with the decoder");
		ReplayPlayer player(GpuDecoder::factory(meter), {}, &gpu);
		CHECK(player.state().fallback == DecodeFallback::None);
		REQUIRE(player.load(gopsOf(clip)));
		showFirst(screen, player, expected, false);
		CHECK(player.state().fallback == DecodeFallback::NoSharedTextures);
		player.step(1);
		checkTick(screen, player, expected);
		CHECK(player.state().fallback == DecodeFallback::NoSharedTextures);
		CHECK(gpu.prepares == 0);
		CHECK(said.lines == 1);
		CHECK(blamed.lines == 0);
	}

	// Without GpuPictures there is no better path to miss.
	GpuMeter meter;
	const LogCounter said("The graphics card did not decode a replay");
	ReplayPlayer player(GpuDecoder::factory(meter));
	REQUIRE(player.load(gopsOf(clip)));
	showFirst(screen, player, expected, false);
	CHECK(player.state().fallback == DecodeFallback::None);
	CHECK(said.lines == 0);
}

TEST_CASE_METHOD(ObsFixture, "a replay player shows no picture on the GPU of the clip before", "[obs][player]")
{
	const Clip clip = captureClip(4);
	REQUIRE(clip.gops().size() >= 4);
	const std::vector<ExpectedFrame> expected = expectedFrames(clip);
	const Clip later({clip.gops().begin() + 2, clip.gops().end()}, Nanoseconds::min(), Nanoseconds::max());
	const std::vector<ExpectedFrame> laterExpected = expectedFrames(later);
	REQUIRE(laterExpected.front().number != expected.front().number);

	Screen screen;
	FakeGpuPictures gpu;
	GpuMeter meter;
	ReplayPlayer player(GpuDecoder::factory(meter), {}, &gpu);
	REQUIRE(player.load(gopsOf(clip)));
	showFirst(screen, player, expected, true);
	player.step(3);
	checkTick(screen, player, expected);

	// A picture of the clip before is published and waiting when the next clip loads.
	player.step(1);
	player.tick(kTick);
	Screen::decodeAll(player);
	REQUIRE(player.load(gopsOf(later)));
	player.tick(kTick);
	CHECK_FALSE(player.state().drawn);
	CHECK_FALSE(screen.draw(player).drawn);
	CHECK_FALSE(player.state().drawn);

	// The picture on screen is still of the clip before while the first one of the new
	// clip cannot be taken.
	Screen::decodeAll(player);
	gpu.busy = true;
	CHECK_FALSE(screen.draw(player).drawn);
	CHECK_FALSE(player.state().drawn);
	gpu.busy = false;

	// The textures are of the right size already, so the new clip shows at once.
	const Shown shown = screen.draw(player);
	CHECK(shown.drawn);
	CHECK(shown.number == laterExpected.front().number);
	CHECK(player.state().drawn == size_t{0});
	player.step(2);
	CHECK(checkTick(screen, player, laterExpected).frame == 2);
}

TEST_CASE_METHOD(ObsFixture, "a replay player drawn from another thread reports no frame of the clip before",
		 "[obs][player]")
{
	const Clip clip = captureClip(4);
	REQUIRE(clip.gops().size() >= 4);
	const std::vector<ExpectedFrame> expected = expectedFrames(clip);
	const Clip later({clip.gops().begin() + 2, clip.gops().end()}, Nanoseconds::min(), Nanoseconds::max());
	const std::vector<ExpectedFrame> laterExpected = expectedFrames(later);
	REQUIRE(laterExpected.front().number != expected.front().number);

	Screen screen;
	FakeGpuPictures pictures;
	HeldDraw gpu(pictures);
	GpuMeter meter;
	ReplayPlayer player(GpuDecoder::factory(meter), {}, &gpu);
	REQUIRE(player.load(gopsOf(clip)));
	showFirst(screen, player, expected, true);
	player.step(3);
	checkTick(screen, player, expected);

	// Something other than the source draws it, inside the graphics context on a thread
	// of its own, while a tick takes the next clip in. Nothing between the thread's start
	// and its join throws, since a thread left joinable ends the run.
	std::unique_ptr<ClipGops> next = gopsOf(later);
	gpu.hold();
	bool drawnElsewhere = false;
	std::thread drawer([&] { drawnElsewhere = screen.drawUnchecked(player); });
	const bool held = gpu.waitForDraw();
	const uint64_t number = player.load(std::move(next));
	player.tick(kTick);
	gpu.release();
	drawer.join();
	REQUIRE(held);
	REQUIRE(number != 0);

	// That render() drew the frame of the clip before, which is not a frame of this one.
	CHECK(drawnElsewhere);
	const PlayerState state = player.state();
	CHECK(state.clip == number);
	CHECK_FALSE(state.drawn);

	// Nothing is drawn of either clip until the new one's first frame is decoded.
	CHECK_FALSE(screen.draw(player).drawn);
	CHECK_FALSE(player.state().drawn);
	Screen::decodeAll(player);
	const Shown shown = screen.draw(player);
	CHECK(shown.drawn);
	CHECK(shown.number == laterExpected.front().number);
	CHECK(player.state().drawn == size_t{0});
	player.step(2);
	CHECK(checkTick(screen, player, laterExpected).frame == 2);
}

TEST_CASE_METHOD(ObsFixture, "a replay player asked to hold draws the picture on screen until the next clip's first",
		 "[obs][player]")
{
	const Clip clip = captureClip(4);
	REQUIRE(clip.gops().size() >= 4);
	const std::vector<ExpectedFrame> expected = expectedFrames(clip);
	const Clip later({clip.gops().begin() + 2, clip.gops().end()}, Nanoseconds::min(), Nanoseconds::max());
	const std::vector<ExpectedFrame> laterExpected = expectedFrames(later);
	REQUIRE(laterExpected.front().number != expected[3].number);

	struct Case {
		bool fromGpu;
		bool toGpu;
		uint32_t crop;
		bool refused;
	};
	Screen screen;
	for (const Case &next : {Case{false, false, 0, false}, Case{false, false, 2, false}, Case{true, true, 0, false},
				 Case{true, true, 2, false}, Case{true, true, 2, true}, Case{true, false, 0, false},
				 Case{false, true, 0, false}}) {
		CAPTURE(next.fromGpu, next.toGpu, next.crop, next.refused);
		FakeGpuPictures gpu;
		GpuMeter meter;
		meter.onGpu = next.fromGpu;
		ReplayPlayer player(GpuDecoder::factory(meter), {}, &gpu);
		REQUIRE(player.load(gopsOf(clip)));
		showFirst(screen, player, expected, next.fromGpu);
		player.step(3);
		checkTick(screen, player, expected);
		const DecodeFallback heldFallback = next.fromGpu ? DecodeFallback::None
								 : DecodeFallback::NotDecodedOnGpu;

		const auto checkHeld = [&] {
			const Shown shown = screen.draw(player);
			CHECK(shown.drawn);
			CHECK(shown.number == expected[3].number);
			const PlayerState state = player.state();
			CHECK_FALSE(state.drawn);
			CHECK(state.width == kClipWidth);
			CHECK(state.height == kClipHeight);
			// Still of the picture held, even once the next clip's cannot be on the GPU.
			CHECK(state.fallback == heldFallback);
		};

		// A newer picture of the clip before is ready when the next one loads, and that one
		// gives way to a third before anything of it is decoded.
		player.step(1);
		player.tick(kTick);
		Screen::decodeAll(player);
		REQUIRE(player.load(gopsOf(clip), UntilReady::HoldPicture));
		player.tick(kTick);
		checkHeld();
		const uint64_t number = player.load(gopsOf(later), UntilReady::HoldPicture);
		REQUIRE(number != 0);
		player.tick(kTick);
		CHECK(player.state().clip == number);
		CHECK(player.state().frames == laterExpected.size());
		for (int pass = 0; pass < 3; ++pass) {
			checkHeld();
			player.tick(kTick);
		}

		meter.onGpu = next.toGpu;
		meter.crop = next.crop;
		gpu.refuse = next.refused ? DecodeFallback::TexturesFailed : DecodeFallback::None;
		Screen::decodeAll(player);
		// Of a size there is no room for, it cannot be published before the render() that
		// makes the room, or finds that there can be none.
		const bool preparing = next.toGpu && (!next.fromGpu || next.crop != 0);
		if (preparing) {
			checkHeld();
			checkHeld();
			Screen::decodeAll(player);
		}
		if (next.toGpu && !next.refused) {
			gpu.busy = true;
			checkHeld();
			checkHeld();
			gpu.busy = false;
		}

		Shown shown = screen.draw(player);
		CHECK(shown.drawn);
		CHECK(shown.number == laterExpected.front().number);
		const PlayerState state = player.state();
		CHECK(state.drawn == size_t{0});
		CHECK(state.width == kClipWidth - next.crop);
		CHECK(state.height == kClipHeight - next.crop);
		const DecodeFallback onCpu = next.refused ? DecodeFallback::TexturesFailed
							  : DecodeFallback::NotDecodedOnGpu;
		CHECK(state.fallback == (next.toGpu && !next.refused ? DecodeFallback::None : onCpu));

		player.step(2);
		shown = screen.frame(player);
		CHECK(shown.drawn);
		CHECK(shown.number == laterExpected[2].number);
		CHECK(player.state().drawn == size_t{2});
	}
}

TEST_CASE_METHOD(ObsFixture, "a clip that plays stays on its first frame until that one can be drawn", "[obs][player]")
{
	const Clip clip = captureClip(4);
	const std::vector<ExpectedFrame> expected = expectedFrames(clip);
	const Clip later({clip.gops().begin() + 2, clip.gops().end()}, Nanoseconds::min(), Nanoseconds::max());
	const std::vector<ExpectedFrame> laterExpected = expectedFrames(later);
	const Nanoseconds start = laterExpected.front().time;

	struct Case {
		UntilReady until;
		bool onGpu;
		uint32_t crop;
	};
	Screen screen;
	for (const Case &next : {Case{UntilReady::HoldPicture, false, 0}, Case{UntilReady::HoldPicture, false, 2},
				 Case{UntilReady::HoldPicture, true, 0}, Case{UntilReady::HoldPicture, true, 2},
				 Case{UntilReady::DrawNothing, false, 0}, Case{UntilReady::DrawNothing, true, 0}}) {
		CAPTURE(next.until, next.onGpu, next.crop);
		const bool holds = next.until == UntilReady::HoldPicture;
		FakeGpuPictures gpu;
		GpuMeter meter;
		meter.onGpu = next.onGpu;
		ReplayPlayer player(GpuDecoder::factory(meter), {}, &gpu);
		REQUIRE(player.load(gopsOf(clip)));
		showFirst(screen, player, expected, next.onGpu);

		// However long it takes, and then not one frame of it is left out.
		REQUIRE(player.load(gopsOf(later), next.until));
		player.play();
		meter.crop = next.crop;
		for (int tick = 0; tick < 10; ++tick) {
			player.tick(kTick);
			const Shown shown = screen.draw(player);
			CHECK(shown.drawn == holds);
			const PlayerState state = player.state();
			CHECK(state.playing);
			CHECK(state.position == start);
			CHECK_FALSE(state.drawn);
		}
		Screen::decodeAll(player);
		player.tick(kTick);
		// The tick makes the room for a picture of another size, which comes again after.
		if (next.onGpu && next.crop != 0) {
			CHECK_FALSE(player.state().drawn);
			CHECK(player.state().position == start);
			Screen::decodeAll(player);
			player.tick(kTick);
		}
		CHECK(player.state().position == start);
		// What would be asked for next is decoded before this one is drawn.
		Screen::decodeAll(player);
		CHECK(screen.draw(player).number == laterExpected.front().number);
		CHECK(player.state().drawn == size_t{0});
		for (int tick = 1; tick <= 3; ++tick) {
			player.tick(kTick);
			CHECK(player.state().position == start + tick * kTick);
		}

		// With the picture there by the next tick, that tick moves it as if nothing had
		// been waited for, also when a render() came between and made the room on the GPU.
		for (const bool drawn : {false, true}) {
			CAPTURE(drawn);
			meter.crop = next.crop - meter.crop;
			REQUIRE(player.load(gopsOf(clip), next.until));
			player.play();
			player.tick(kTick);
			CHECK(player.state().position == expected.front().time);
			Screen::decodeAll(player);
			if (drawn) {
				screen.draw(player, false);
			}
			player.tick(kTick);
			CHECK(player.state().position == expected.front().time + kTick);
			Screen::decodeAll(player);
			player.tick(kTick);
			CHECK(player.state().position == expected.front().time + 2 * kTick);
		}
	}
}

TEST_CASE_METHOD(ObsFixture, "a clip whose first picture never comes is over when it would have been", "[obs][player]")
{
	const Clip clip = captureClip(4);
	const std::vector<ExpectedFrame> expected = expectedFrames(clip);
	std::vector<Nanoseconds> times;
	for (const ExpectedFrame &frame : expected) {
		times.push_back(frame.time);
	}

	for (const int32_t rate : {500, 1000, 2000}) {
		CAPTURE(rate);
		tapeloop::Playhead unheld;
		unheld.load(times);
		unheld.setRate(rate);
		unheld.play();
		ReplayPlayer player(makeDecoder);
		REQUIRE(player.load(gopsOf(clip), UntilReady::HoldPicture));
		player.setRate(rate);
		player.play();
		player.tick(kTick);
		int ticks = 0;
		while (unheld.playing()) {
			CHECK(player.state().playing);
			CHECK(player.state().position == times.front());
			unheld.advance(kTick);
			player.tick(kTick);
			++ticks;
		}
		CHECK(ticks > 10);
		CHECK(player.state().ended);
		CHECK(player.state().position == times.back());

		// A seek and another speed count from when they come.
		player.play();
		for (int tick = 0; tick < 10; ++tick) {
			player.tick(kTick);
		}
		player.seek(times.back() - 200ms);
		player.setRate(2000);
		player.tick(0ns);
		player.tick(90ms);
		CHECK(player.state().playing);
		CHECK(player.state().position == times.back() - 200ms);
		player.setRate(1000);
		player.tick(0ns);
		player.tick(19ms);
		CHECK(player.state().playing);
		player.tick(1ms);
		CHECK(player.state().ended);

		// Played again, it waits again.
		player.play();
		player.tick(0ns);
		player.tick(kTick);
		CHECK(player.state().playing);
		CHECK_FALSE(player.state().ended);
		CHECK(player.state().position == times.front());
	}
}

TEST_CASE_METHOD(ObsFixture, "a clip whose first picture cannot be had plays on without it", "[obs][player]")
{
	const Clip clip = captureClip(4);
	const std::vector<ExpectedFrame> expected = expectedFrames(clip);
	const Nanoseconds start = expected.front().time;
	Screen screen;
	ReadMeter reads;
	GpuMeter pictures;
	pictures.onGpu = false;
	ReplayPlayer::DecoderFactory decoders = GpuDecoder::factory(pictures);
	SECTION("as its footage cannot be read")
	{
		reads.gone = true;
	}
	SECTION("as its footage is damaged")
	{
		reads.damaged = true;
	}
	SECTION("as its frames have none")
	{
		pictures.empty = true;
	}
	SECTION("as there is no decoder")
	{
		decoders = [](bool) {
			return nullptr;
		};
	}
	SECTION("as memory runs out making the decoder")
	{
		decoders = [](bool) -> std::unique_ptr<PictureDecoder> {
			throw std::bad_alloc();
		};
	}

	ReplayPlayer player(decoders, {}, nullptr, handClock());
	REQUIRE(player.load(std::make_unique<MeteredGops>(clip, reads), UntilReady::HoldPicture));
	player.play();
	for (int tick = 0; tick < 5; ++tick) {
		player.tick(kTick);
		CHECK(player.state().position == start);
	}
	Screen::decodeAll(player);
	// From where it would be: four of those ticks could have moved it.
	for (int tick = 5; tick <= 7; ++tick) {
		player.tick(kTick);
		CHECK(player.state().position == start + tick * kTick);
	}
	Screen::decodeAll(player);
	CHECK_FALSE(screen.draw(player).drawn);

	// Footage that can be read later shows from where the clip is by then.
	if (reads.gone) {
		reads.gone = false;
		testTime += kGopRetryInterval;
		checkTick(screen, player, expected);
		CHECK(player.state().position == start + 8 * kTick);
	}
	player.tick(1min);
	CHECK(player.state().ended);
}

TEST_CASE_METHOD(ObsFixture, "a clip whose first picture is slow to fail lasts no longer for it", "[obs][player]")
{
	const Clip clip = captureClip(4);
	std::vector<Nanoseconds> times;
	for (const ExpectedFrame &frame : expectedFrames(clip)) {
		times.push_back(frame.time);
	}

	for (const int32_t rate : {1000, 2000}) {
		for (const int slow : {1, 2, 20}) {
			CAPTURE(rate, slow);
			tapeloop::Playhead unheld;
			unheld.load(times);
			unheld.setRate(rate);
			unheld.play();
			ReadMeter reads;
			reads.gone = true;
			ReplayPlayer player(makeDecoder, {}, nullptr, handClock());
			REQUIRE(player.load(std::make_unique<MeteredGops>(clip, reads), UntilReady::HoldPicture));
			player.setRate(rate);
			player.play();
			player.tick(kTick);
			for (int tick = 1; unheld.playing(); ++tick) {
				CHECK(player.state().playing);
				if (tick >= slow) {
					Screen::decodeAll(player);
				}
				unheld.advance(kTick);
				player.tick(kTick);
				CHECK(player.state().position == (tick < slow ? times.front() : unheld.position()));
			}
			CHECK(player.state().ended);
		}
	}

	// A pause leaves it where it would be too, but not one that the user moved.
	for (const bool moved : {false, true}) {
		CAPTURE(moved);
		ReadMeter reads;
		reads.gone = true;
		ReplayPlayer player(makeDecoder, {}, nullptr, handClock());
		REQUIRE(player.load(std::make_unique<MeteredGops>(clip, reads), UntilReady::HoldPicture));
		player.play();
		for (int tick = 0; tick < 4; ++tick) {
			player.tick(kTick);
		}
		player.pause();
		if (moved) {
			player.seek(times.back());
		}
		player.tick(0ns);
		Screen::decodeAll(player);
		player.tick(kTick);
		CHECK_FALSE(player.state().playing);
		CHECK(player.state().position == (moved ? times.back() : times.front() + 3 * kTick));
	}

	// Moved to where it stands, it counts from there again.
	for (const bool stepped : {false, true}) {
		CAPTURE(stepped);
		ReadMeter reads;
		reads.gone = true;
		ReplayPlayer player(makeDecoder, {}, nullptr, handClock());
		REQUIRE(player.load(std::make_unique<MeteredGops>(clip, reads), UntilReady::HoldPicture));
		player.play();
		for (int tick = 0; tick <= 60; ++tick) {
			player.tick(kTick);
		}
		REQUIRE(player.state().playing);
		REQUIRE(player.state().position == times.front());
		if (stepped) {
			player.step(-1);
			player.play();
		} else {
			player.seekFromStart(0ns);
		}
		player.tick(kTick);
		player.tick(kTick);
		Screen::decodeAll(player);
		player.tick(kTick);
		CHECK(player.state().position == times.front() + 2 * kTick);
	}
}

TEST_CASE_METHOD(ObsFixture, "the controls given while a clip waits for its first picture all count", "[obs][player]")
{
	const Clip clip = captureClip(4);
	const std::vector<ExpectedFrame> expected = expectedFrames(clip);
	const Nanoseconds start = expected.front().time;
	Screen screen;
	ReplayPlayer player(makeDecoder);
	REQUIRE(player.load(gopsOf(clip), UntilReady::HoldPicture));
	player.play();
	player.tick(kTick);
	player.tick(kTick);
	REQUIRE(player.state().position == start);

	Nanoseconds from = start;
	int32_t rate = 1000;
	SECTION("a pause")
	{
		player.togglePause();
		player.tick(kTick);
		CHECK_FALSE(player.state().playing);
		// The time paused is none of what it waits.
		player.tick(1min);
		player.togglePause();
		player.tick(kTick);
	}
	SECTION("a speed")
	{
		player.faster();
		player.tick(kTick);
		rate = 2000;
	}
	SECTION("a step")
	{
		player.step(2);
		player.tick(kTick);
		CHECK(player.state().frame == 2);
		CHECK_FALSE(player.state().playing);
		player.play();
		player.tick(kTick);
		from = expected[2].time;
	}
	SECTION("a seek")
	{
		from = start + 100ms;
		player.seekFromStart(100ms);
		player.tick(kTick);
	}
	SECTION("a scrub")
	{
		player.holdScrub(ScrubHolder::Dock, ScrubDirection::Forward);
		player.tick(kTick);
		player.tick(200ms);
		// Half speed is what a scrub starts at.
		from = start + 100ms;
		CHECK(player.state().position == from);
		player.releaseScrub(ScrubHolder::Dock, ScrubDirection::Forward);
		player.tick(0ns);
	}
	SECTION("a turn back, which has nowhere to go until it is played from the end")
	{
		player.reverse();
		for (int tick = 0; tick < 3; ++tick) {
			player.tick(kTick);
		}
		CHECK_FALSE(player.state().playing);
		CHECK(player.state().position == start);
		CHECK_FALSE(player.state().ended);
		player.play();
		player.tick(kTick);
		from = expected.back().time;
		rate = -1000;
	}

	for (int tick = 0; tick < 3; ++tick) {
		player.tick(kTick);
		const PlayerState state = player.state();
		CHECK(state.playing);
		CHECK(state.rate == rate);
		CHECK(state.position == from);
	}
	Screen::decodeAll(player);
	checkTick(screen, player, expected);
	CHECK(player.state().position == from);
	const PlayerState state = checkTick(screen, player, expected);
	CHECK(state.position >= from + kTick * rate / 1000 - 1ns);
	CHECK(state.position <= from + kTick * rate / 1000 + 1ns);
}

TEST_CASE_METHOD(ObsFixture, "a replay player has its first picture ready on the GPU before anything draws it",
		 "[obs][player]")
{
	const Clip clip = captureClip(2);
	const std::vector<ExpectedFrame> expected = expectedFrames(clip);
	Screen screen;
	for (const bool refused : {false, true}) {
		CAPTURE(refused);
		FakeGpuPictures gpu;
		gpu.refuse = refused ? DecodeFallback::TexturesFailed : DecodeFallback::None;
		GpuMeter meter;
		ReplayPlayer player(GpuDecoder::factory(meter), {}, &gpu);
		REQUIRE(player.load(gopsOf(clip)));
		player.tick(0ns);
		Screen::decodeAll(player);
		CHECK(gpu.prepares == 0);
		player.tick(0ns);
		CHECK(gpu.prepares == 1);
		Screen::decodeAll(player);
		CHECK(player.state().width == 0);
		player.tick(0ns);
		CHECK_FALSE(player.decodeNext());
		CHECK_FALSE(player.state().drawn);
		CHECK(player.state().width == kClipWidth);
		CHECK(player.state().height == kClipHeight);

		const Shown shown = screen.draw(player);
		CHECK(shown.drawn);
		CHECK(shown.number == expected[0].number);
		CHECK(player.state().drawn == size_t{0});
		CHECK(gpu.prepares == 1);
	}

	// With room for its pictures, a tick does not wait for whoever is drawing.
	FakeGpuPictures gpu;
	GpuMeter meter;
	ReplayPlayer player(GpuDecoder::factory(meter), {}, &gpu);
	REQUIRE(player.load(gopsOf(clip)));
	showFirst(screen, player, expected, true);
	std::promise<void> ticked;
	std::future<void> done = ticked.get_future();
	obs_enter_graphics();
	std::thread ticking([&] {
		for (int i = 0; i < 3; ++i) {
			player.step(1);
			player.tick(0ns);
			Screen::decodeAll(player);
		}
		ticked.set_value();
	});
	const std::future_status status = done.wait_for(10s);
	obs_leave_graphics();
	ticking.join();
	CHECK(status == std::future_status::ready);
	CHECK(player.state().frame == 3);
}

TEST_CASE_METHOD(ObsFixture, "a tick waiting to draw makes room for the size pictures have by then", "[obs][player]")
{
	const Clip clip = captureClip(2);
	Screen screen;
	FakeGpuPictures gpu;
	GpuMeter meter;
	ReplayPlayer player(GpuDecoder::factory(meter), {}, &gpu);
	REQUIRE(player.load(gopsOf(clip)));
	player.tick(0ns);
	Screen::decodeAll(player);
	REQUIRE(gpu.prepares == 0);

	// The tick finds pictures of one size and waits for whoever is drawing, who finds
	// pictures of another. Nothing between the thread's start and its join throws.
	player.step(1);
	obs_enter_graphics();
	std::thread ticking([&] { player.tick(0ns); });
	const bool waits = waitFor([&] { return player.state().frame == 1; }, 10s);
	meter.crop = 2;
	while (player.decodeNext()) {
	}
	screen.drawUnchecked(player);
	obs_leave_graphics();
	ticking.join();
	REQUIRE(waits);

	CHECK(gpu.prepares == 1);
	Screen::decodeAll(player);
	CHECK(screen.draw(player, false).drawn);
	CHECK(player.state().drawn == size_t{1});
	CHECK(player.state().width == kClipWidth - 2);
	CHECK(gpu.prepares == 1);
}

TEST_CASE_METHOD(ObsFixture, "a replay player reports the size of its clip's picture once it is on screen or due",
		 "[obs][player]")
{
	const Clip clip = captureClip(2);
	Screen screen;
	GpuMeter meter;
	ReplayPlayer player(GpuDecoder::factory(meter));
	REQUIRE(player.load(gopsOf(clip)));
	player.tick(0ns);
	Screen::decodeAll(player);

	// The picture that waits is of the clip before.
	REQUIRE(player.load(gopsOf(clip)));
	player.tick(0ns);
	CHECK(player.state().width == 0);
	Screen::decodeAll(player);
	player.tick(0ns);
	CHECK(player.state().width == kClipWidth);
	CHECK(player.state().height == kClipHeight);
	REQUIRE(screen.draw(player).drawn);

	// One that waits while another is on screen changes the size when it is drawn.
	meter.crop = 2;
	player.step(1);
	player.tick(0ns);
	Screen::decodeAll(player);
	player.tick(0ns);
	CHECK(player.state().width == kClipWidth);
	CHECK(player.state().height == kClipHeight);
	REQUIRE(screen.draw(player, false).drawn);
	CHECK(player.state().width == kClipWidth - 2);
	CHECK(player.state().height == kClipHeight - 2);
}

TEST_CASE_METHOD(ObsFixture, "a replay player lets go of a picture held once a clip loads without holding",
		 "[obs][player]")
{
	const Clip clip = captureClip(2);
	const std::vector<ExpectedFrame> expected = expectedFrames(clip);
	constexpr UntilReady kHold = UntilReady::HoldPicture;

	Screen screen;
	for (const bool onGpu : {false, true}) {
		CAPTURE(onGpu);
		FakeGpuPictures gpu;
		GpuMeter meter;
		meter.onGpu = onGpu;
		ReplayPlayer player(GpuDecoder::factory(meter), {}, &gpu);
		// Shows the third frame, then holds it for a clip nothing is decoded of yet.
		const auto hold = [&] {
			REQUIRE(player.load(gopsOf(clip)));
			player.step(3);
			player.tick(0ns);
			Screen::decodeAll(player);
			if (!screen.draw(player).drawn) {
				Screen::decodeAll(player);
				REQUIRE(screen.draw(player).drawn);
			}
			REQUIRE(player.load(gopsOf(clip), kHold));
			player.tick(0ns);
			const Shown shown = screen.draw(player);
			REQUIRE(shown.drawn);
			REQUIRE(shown.number == expected[3].number);
		};
		const auto checkGone = [&] {
			player.tick(0ns);
			CHECK_FALSE(screen.draw(player).drawn);
			CHECK_FALSE(player.state().drawn);
			// Holding again brings nothing back.
			REQUIRE(player.load(gopsOf(clip), kHold));
			player.tick(0ns);
			CHECK_FALSE(screen.draw(player).drawn);
		};

		hold();
		REQUIRE(player.load(gopsOf(clip)));
		checkGone();

		// Nor does a clip that holds and comes before the tick or the render() that would
		// have let go of it.
		hold();
		REQUIRE(player.load(gopsOf(clip)));
		REQUIRE(player.load(gopsOf(clip), kHold));
		checkGone();
		hold();
		REQUIRE(player.load(gopsOf(clip)));
		player.tick(0ns);
		REQUIRE(player.load(gopsOf(clip), kHold));
		checkGone();

		// There is nothing to wait for when nothing was loaded.
		hold();
		REQUIRE(player.load(nullptr));
		checkGone();
		hold();
		REQUIRE(player.load(nullptr, kHold));
		checkGone();
	}

	// A device rebuild takes a picture held on the GPU with it.
	FakeGpuPictures gpu;
	GpuMeter meter;
	ReplayPlayer player(GpuDecoder::factory(meter), {}, &gpu);
	REQUIRE(player.load(gopsOf(clip)));
	showFirst(screen, player, expected, true);
	meter.crop = 2;
	REQUIRE(player.load(gopsOf(clip), kHold));
	player.tick(0ns);
	Screen::decodeAll(player);
	REQUIRE(screen.draw(player).drawn);
	gpu.rebuild();
	CHECK_FALSE(screen.draw(player).drawn);
	Screen::decodeAll(player);
	CHECK(screen.draw(player).drawn);
	CHECK(player.state().drawn == size_t{0});
	CHECK(player.state().width == kClipWidth - 2);
}

TEST_CASE_METHOD(ObsFixture, "a replay player hands its picture over again after a device rebuild", "[obs][player]")
{
	const Clip clip = captureClip(2);
	const std::vector<ExpectedFrame> expected = expectedFrames(clip);

	Screen screen;
	for (const bool onGpu : {true, false}) {
		CAPTURE(onGpu);
		FakeGpuPictures gpu;
		GpuMeter meter;
		meter.onGpu = onGpu;
		ReplayPlayer player(GpuDecoder::factory(meter), {}, &gpu);
		REQUIRE(player.load(gopsOf(clip)));
		showFirst(screen, player, expected, onGpu);
		player.step(3);
		const PlayerState held = checkTick(screen, player, expected);
		const size_t pictures = meter.pictures;

		// A picture on the GPU is gone at once. One in memory is still drawn, though in
		// OBS its texture may have lost what it held.
		gpu.rebuild();
		CHECK(screen.draw(player).drawn == !onGpu);
		CHECK(player.state().drawn.has_value() == !onGpu);

		// One request brings the frame back.
		REQUIRE(player.decodeNext());
		CHECK_FALSE(player.decodeNext());
		CHECK(meter.pictures == pictures + 1);
		Shown shown = screen.draw(player);
		CHECK(shown.drawn);
		CHECK(shown.number == expected[held.frame].number);
		CHECK(player.state().drawn == held.frame);

		// Nothing more is asked while nothing changes.
		for (int tick = 0; tick < 3; ++tick) {
			player.tick(kTick);
			CHECK_FALSE(player.decodeNext());
			shown = screen.draw(player);
			CHECK(shown.number == expected[held.frame].number);
		}
		CHECK(meter.pictures == pictures + 1);
	}
}

TEST_CASE_METHOD(ObsFixture, "a replay player whose GPU pictures cannot be prepared decodes in memory instead",
		 "[obs][player]")
{
	const Clip clip = captureClip(3);
	REQUIRE(clip.gops().size() >= 3);
	const std::vector<ExpectedFrame> expected = expectedFrames(clip);
	const std::vector<size_t> starts = gopStarts(clip, expected);

	Screen screen;
	FakeGpuPictures gpu;
	gpu.refuse = DecodeFallback::TexturesFailed;
	GpuMeter meter;
	const LogCounter said("so it decodes them in memory from now on");
	ReplayPlayer player(GpuDecoder::factory(meter), {}, &gpu);
	REQUIRE(player.load(gopsOf(clip)));
	player.step(2);

	// The render that finds the picture cannot be shown on the GPU draws nothing, and
	// the frame the playhead is on comes back in memory.
	player.tick(kTick);
	Screen::decodeAll(player);
	CHECK_FALSE(screen.draw(player).drawn);
	CHECK(gpu.prepares == 1);
	Screen::decodeAll(player);
	const Shown shown = screen.draw(player);
	CHECK(shown.drawn);
	CHECK(shown.number == expected[2].number);
	CHECK(player.state().drawn == size_t{2});
	CHECK(meter.gpuDecoders == 1);
	CHECK(meter.memoryDecoders == 1);

	// The GpuPictures is not prepared again, even once it could be.
	gpu.refuse = DecodeFallback::None;
	const size_t last = starts[0] + 2;
	for (size_t frame = 3; frame <= last; ++frame) {
		player.step(1);
		CHECK(checkTick(screen, player, expected).frame == frame);
	}
	for (size_t frame = last; frame-- > starts[0] - 3;) {
		player.step(-1);
		CHECK(checkTick(screen, player, expected).frame == frame);
	}
	for (const size_t frame : {expected.size() - 1, starts[0] - 1}) {
		player.seek(expected[frame].time);
		CHECK(checkTick(screen, player, expected).frame == frame);
	}

	// The next clip is decoded in memory from its first frame.
	REQUIRE(player.load(gopsOf(clip)));
	checkTick(screen, player, expected, 0ns);
	player.step(1);
	CHECK(checkTick(screen, player, expected).frame == 1);

	CHECK(gpu.prepares == 1);
	CHECK(gpu.publishes == 0);
	CHECK(meter.gpuDecoders == 1);
	CHECK(meter.memoryDecoders == 1);
	CHECK(said.lines == 1);
}

TEST_CASE_METHOD(ObsFixture, "a replay player bounds its decoded cache by the memory its frames are in",
		 "[obs][player]")
{
	constexpr size_t kMiB = size_t{1} << 20;
	const Clip clip = captureClip(2);
	const std::vector<ExpectedFrame> expected = expectedFrames(clip);
	// A discrete adapter of 1 GiB in a computer of 8 GiB.
	const PlayerMemory discrete{{1024 * kMiB, 8192 * kMiB}, FrameMemory::Video};

	Screen screen;
	FakeGpuPictures gpu;
	GpuMeter meter;
	{
		// The default does not fit either, and no size set does better.
		ReplayPlayer player(GpuDecoder::factory(meter), discrete, &gpu);
		CHECK(player.cacheBounds().leastMiB == 128);
		CHECK(player.cacheBounds().mostMiB == 256);
		CHECK(player.cacheBytes() == 0);
		REQUIRE(player.load(gopsOf(clip)));
		showFirst(screen, player, expected, true);
		CHECK(player.cacheBytes() == 256 * kMiB);
		player.setCacheSize(1024);
		REQUIRE(player.load(gopsOf(clip)));
		checkTick(screen, player, expected, 0ns);
		CHECK(player.cacheBytes() == 256 * kMiB);
	}
	{
		// An integrated adapter keeps them in system memory.
		ReplayPlayer player(GpuDecoder::factory(meter), {discrete.sizes, FrameMemory::System}, &gpu);
		CHECK(player.cacheBounds().mostMiB == 2048);
		player.setCacheSize(4096);
		REQUIRE(player.load(gopsOf(clip)));
		checkTick(screen, player, expected, 0ns);
		CHECK(player.cacheBytes() == 2048 * kMiB);
	}
	CHECK(meter.memoryDecoders == 0);
	{
		// So does a decoder on the CPU, whatever the adapter has.
		ReplayPlayer player(makeDecoder, discrete);
		CHECK(player.cacheBounds().mostMiB == 2048);
		player.setCacheSize(1024);
		REQUIRE(player.load(gopsOf(clip)));
		checkTick(screen, player, expected, 0ns);
		CHECK(player.cacheBytes() == 1024 * kMiB);
	}
	{
		// And the decoder made in place of one whose pictures cannot be shown on the GPU,
		// with the size the clip was loaded with.
		FakeGpuPictures refusing;
		refusing.refuse = DecodeFallback::TexturesFailed;
		ReplayPlayer player(GpuDecoder::factory(meter), discrete, &refusing);
		player.setCacheSize(1024);
		REQUIRE(player.load(gopsOf(clip)));
		player.setCacheSize(2048);
		CHECK_FALSE(screen.frame(player, 0ns).drawn);
		CHECK(player.cacheBytes() == 256 * kMiB);
		checkTick(screen, player, expected, 0ns);
		CHECK(meter.memoryDecoders == 1);
		CHECK(player.cacheBytes() == 1024 * kMiB);
		CHECK(player.cacheBounds().mostMiB == 2048);
	}
}

TEST_CASE_METHOD(ObsFixture, "a decoder asked for the GPU that answers in memory has system memory's bound",
		 "[obs][player]")
{
	constexpr size_t kMiB = size_t{1} << 20;
	const Clip clip = captureClip(2);
	const std::vector<ExpectedFrame> expected = expectedFrames(clip);
	// A small card whose bound cuts the default short, and a large one in a computer with
	// little memory of its own.
	const PlayerMemory small{{1024 * kMiB, 16384 * kMiB}, FrameMemory::Video};
	const PlayerMemory large{{24576 * kMiB, 4096 * kMiB}, FrameMemory::Video};

	Screen screen;
	FakeGpuPictures gpu;
	GpuMeter meter;
	meter.onGpu = false;
	{
		ReplayPlayer player(GpuDecoder::factory(meter), small, &gpu);
		REQUIRE(player.load(gopsOf(clip)));
		checkTick(screen, player, expected, 0ns);
		CHECK(player.cacheBytes() == 512 * kMiB);
		CHECK(player.cacheBounds().mostMiB == 4096);
	}
	{
		ReplayPlayer player(GpuDecoder::factory(meter), large, &gpu);
		CHECK(player.cacheBounds().mostMiB == 4096);
		player.setCacheSize(4096);
		REQUIRE(player.load(gopsOf(clip)));
		checkTick(screen, player, expected, 0ns);
		CHECK(player.cacheBytes() == 1024 * kMiB);
		CHECK(player.cacheBounds().mostMiB == 1024);
	}
	CHECK(gpu.prepares == 0);
	CHECK(meter.memoryDecoders == 0);

	// Until the first picture tells, the frames fit in either memory.
	for (const PlayerMemory &memory : {small, large}) {
		const size_t least = memory.sizes.dedicatedVideo < memory.sizes.system ? 256 : 1024;
		CAPTURE(least);
		ReplayPlayer player(GpuDecoder::factory(meter), memory, &gpu);
		player.setCacheSize(4096);
		meter.empty = true;
		REQUIRE(player.load(gopsOf(clip)));
		CHECK_FALSE(screen.frame(player, 0ns).drawn);
		CHECK(player.cacheBytes() == least * kMiB);
		meter.empty = false;
	}

	// One decoder may do one stream on the GPU and another in memory.
	ReplayPlayer player(GpuDecoder::factory(meter), small, &gpu);
	player.setCacheSize(1024);
	for (const bool onGpu : {true, false, true}) {
		CAPTURE(onGpu);
		meter.onGpu = onGpu;
		REQUIRE(player.load(gopsOf(clip)));
		player.tick(0ns);
		Screen::decodeAll(player);
		CHECK(player.cacheBytes() == (onGpu ? 256 : 1024) * kMiB);
		CHECK(player.cacheBounds().mostMiB == (onGpu ? 256 : 4096));
	}
	CHECK(meter.memoryDecoders == 0);
}

TEST_CASE_METHOD(ObsFixture, "a size set for the decoded cache waits for the next clip", "[obs][player]")
{
	constexpr size_t kMiB = size_t{1} << 20;
	const Clip clip = captureClip(2);
	const std::vector<ExpectedFrame> expected = expectedFrames(clip);

	Screen screen;
	ReplayPlayer player(makeDecoder, PlayerMemory{{0, 16384 * kMiB}, FrameMemory::System});
	REQUIRE(player.load(gopsOf(clip)));
	// Given after the load, before any of the clip is decoded.
	player.setCacheSize(1024);
	checkTick(screen, player, expected, 0ns);
	CHECK(player.cacheBytes() == 512 * kMiB);

	// While it is on screen, the clip goes on as it was.
	player.setCacheSize(128);
	player.step(1);
	checkTick(screen, player, expected);
	player.step(-1);
	CHECK(checkTick(screen, player, expected).frame == 0);
	CHECK(player.cacheBytes() == 512 * kMiB);

	// The last size set is the one the next clip gets, and the ones after it.
	player.setCacheSize(2048);
	for (int loads = 0; loads < 2; ++loads) {
		REQUIRE(player.load(gopsOf(clip)));
		checkTick(screen, player, expected, 0ns);
		CHECK(player.cacheBytes() == 2048 * kMiB);
	}
}

TEST_CASE_METHOD(ObsFixture, "a change of the decoded cache does not bring the next read of a GOP forward",
		 "[obs][player]")
{
	constexpr size_t kMiB = size_t{1} << 20;
	const Clip clip = captureClip(4);
	const std::vector<ExpectedFrame> expected = expectedFrames(clip);
	const std::vector<size_t> starts = gopStarts(clip, expected);
	Screen screen;
	FakeGpuPictures gpu;
	GpuMeter meter;
	meter.onGpu = false;
	ReadMeter reads;
	ReplayPlayer player(GpuDecoder::factory(meter), {{1024 * kMiB, 16384 * kMiB}, FrameMemory::Video}, &gpu,
			    handClock());
	player.setCacheSize(1024);

	reads.gone = true;
	REQUIRE(player.load(std::make_unique<MeteredGops>(clip, reads)));
	CHECK_FALSE(screen.frame(player, 0ns).drawn);
	CHECK(player.cacheBytes() == 256 * kMiB);
	player.setCacheSize(128);
	CHECK_FALSE(player.decodeNext());

	// The first picture is in memory after all, which moves the bound of this clip.
	reads.gone = false;
	reads.inMemory = true;
	player.seek(expected[starts[2]].time);
	CHECK(screen.frame(player, 0ns).number == expected[starts[2]].number);
	CHECK(player.cacheBytes() == 1024 * kMiB);

	reads.inMemory = false;
	const int before = reads.reads;
	player.seek(expected.front().time);
	CHECK(screen.frame(player, 0ns).number == expected[starts[2]].number);
	testTime += kGopRetryInterval - 1ns;
	CHECK_FALSE(player.decodeNext());
	CHECK(reads.reads == before);
	testTime += 1ns;
	Screen::decodeAll(player);
	CHECK(screen.draw(player).number == expected.front().number);
}
