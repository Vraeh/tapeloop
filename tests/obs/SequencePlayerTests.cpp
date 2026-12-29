// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "../core/AllocationCounter.hpp"
#include "../core/FakeDecoder.hpp"
#include "../core/FifoWatchdog.hpp"
#include "../core/HeldFiles.hpp"
#include "../core/StoredReplays.hpp"
#include "../core/StoreStall.hpp"
#include "../core/TempDirectory.hpp"
#include "AsyncMedia.hpp"
#include "LogCounter.hpp"
#include "ObsFixture.hpp"
#ifdef __linux__
#include "StatCounter.hpp"
#endif
#include "TestPattern.hpp"
#include "UiTasks.hpp"

#include "core/BufferSettings.hpp"
#include "core/GopReader.hpp"
#include "core/ReplayFormat.hpp"
#include "core/ReplayLibrary.hpp"
#include "core/ReplayPlayerState.hpp"
#include "core/ReplaySequence.hpp"
#include "core/ReplayStore.hpp"
#include "core/ReplayWriter.hpp"
#include "decode/PictureDecoder.hpp"
#include "obs/AirComposition.hpp"
#include "obs/AirEvents.hpp"
#include "obs/CaptureManager.hpp"
#include "obs/ManagerDockBackend.hpp"
#include "obs/ReplayHotkeys.hpp"
#include "obs/ReplayPlayer.hpp"
#include "obs/ReplaySource.hpp"
#include "obs/SequencePlayer.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <obs.h>
#include <obs.hpp>
#include <util/platform.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

using namespace std::chrono_literals;
using tapeloop::AirMediaKind;
using tapeloop::AirPhase;
using tapeloop::AirRefusal;
using tapeloop::AirSettings;
using tapeloop::DecodedFrame;
using tapeloop::DecodeStatus;
using tapeloop::Nanoseconds;
using tapeloop::ReplayIndex;
using tapeloop::ReplayLibrary;
using tapeloop::ReplayStore;
using tapeloop::ScrubDirection;
using tapeloop::ScrubHolder;
using tapeloop::SequenceEntry;
using tapeloop::VideoCodec;
using tapeloop::decode::Picture;
using tapeloop::decode::PictureDecoder;
using tapeloop::obs::AirComposition;
using tapeloop::obs::AirEvent;
using tapeloop::obs::AirListener;
using tapeloop::obs::CaptureHost;
using tapeloop::obs::CaptureManager;
using tapeloop::obs::controlledPlayer;
using tapeloop::obs::exitInOrder;
using tapeloop::obs::handleAirEvent;
using tapeloop::obs::kAirChannel;
using tapeloop::obs::kOutroWait;
using tapeloop::obs::ManagerDockBackend;
using tapeloop::obs::PlayerState;
using tapeloop::obs::pollReplays;
using tapeloop::obs::registerReplaySource;
using tapeloop::obs::ReplayPlayer;
using tapeloop::obs::runScrub;
using tapeloop::obs::SequencePlayer;
using tapeloop::obs::TransitionCatalog;
using tapeloop::obs::TransitionTemplate;
using tapeloop::test::AsyncMedia;
using tapeloop::test::AsyncMediaFixture;
using tapeloop::test::captureOf;
using tapeloop::test::createTestPattern;
using tapeloop::test::FakeDecoder;
using tapeloop::test::Gops;
using tapeloop::test::HeldRead;
using tapeloop::test::HeldWrites;
using tapeloop::test::kMediaStandInId;
using tapeloop::test::kUnopenedFile;
using tapeloop::test::makeGops;
using tapeloop::test::ObsFixture;
using tapeloop::test::sourceOf;
#ifdef __linux__
using tapeloop::test::StatCounter;
#endif
using tapeloop::test::TempDirectory;
using tapeloop::test::UiTasks;
using tapeloop::test::waitFor;

namespace {

// A replay just captured, with a clip of every source the GOPs given: the buffer's GOPs,
// which the test holds, so nothing is read from disk. The frames of each source are numbered
// that many apart from those of the one before.
class Captured {
public:
	Captured(ReplayLibrary &library, const std::vector<std::string> &keys, size_t gops, int64_t apart = 0)
	{
		std::vector<tapeloop::CaptureSource> sources;
		for (const std::string &key : keys) {
			gops_.push_back(makeGops(gops, static_cast<int64_t>(gops_.size()) * apart));
			sources.push_back(sourceOf(key, gops_.back()));
		}
		id_ = library.addCaptured(captureOf("unused", std::move(sources)), "Broadcast");
		REQUIRE(id_ != 0);
	}

	uint64_t id() const noexcept { return id_; }
	// Of the first source.
	Nanoseconds lastFrame() const { return gops_.front().back()->lastTime(); }

private:
	std::vector<Gops> gops_;
	uint64_t id_ = 0;
};

// A replay as a scan finds it: its index stays on disk.
uint64_t addFound(ReplayLibrary &library, const std::filesystem::path &manifest,
		  const std::vector<std::string> &keys = {"a"})
{
	tapeloop::FoundReplay found;
	found.manifest = manifest;
	found.broadcast = "Broadcast";
	found.intact = true;
	found.id = tapeloop::newReplayId();
	for (const std::string &key : keys) {
		found.sources.push_back({key, "Camera " + key});
	}
	const uint64_t id = library.addFound(found);
	REQUIRE(id != 0);
	return id;
}

// Decodes as a FakeDecoder does, and keeps the newest presentation time it was handed.
// Its frames have no picture, so the player shows nothing.
class NewestDecoder final : public PictureDecoder {
public:
	explicit NewestDecoder(std::atomic<int64_t> &newest) : newest_(newest) {}

	DecodeStatus open(VideoCodec codec, std::span<const uint8_t> config) noexcept override
	{
		return decoder_.open(codec, config);
	}

	DecodeStatus send(std::span<const uint8_t> data, int64_t pts, int64_t dts) noexcept override
	{
		if (pts > newest_.load()) {
			newest_.store(pts);
		}
		return decoder_.send(data, pts, dts);
	}

	DecodeStatus receive(DecodedFrame &frame) noexcept override { return decoder_.receive(frame); }
	DecodeStatus flush() noexcept override { return decoder_.flush(); }
	void reset() noexcept override { decoder_.reset(); }
	void release(const DecodedFrame &frame) noexcept override { decoder_.release(frame); }
	void close() noexcept override { decoder_.close(); }
	std::optional<Picture> picture(const DecodedFrame &) const noexcept override { return std::nullopt; }

private:
	std::atomic<int64_t> &newest_;
	FakeDecoder decoder_{[](int64_t pts) { return pts % tapeloop::test::kGopLength == 0; }, 0};
};

// Decodes as a FakeDecoder does, into pictures that are white all over.
class WhiteDecoder final : public PictureDecoder {
public:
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

	std::optional<Picture> picture(const DecodedFrame &) const noexcept override
	{
		static constexpr uint32_t kWidth = 64;
		static constexpr uint32_t kHeight = 36;
		static const std::vector<uint8_t> luma(size_t{kWidth} * kHeight, 235);
		static const std::vector<uint8_t> chroma(size_t{kWidth} * kHeight / 4, 128);
		Picture picture;
		picture.width = kWidth;
		picture.height = kHeight;
		picture.planes = {luma.data(), chroma.data(), chroma.data()};
		picture.strides = {kWidth, kWidth / 2, kWidth / 2};
		return picture;
	}

private:
	FakeDecoder decoder_{[](int64_t pts) { return pts % tapeloop::test::kGopLength == 0; }, 0};
};

// How far apart the frames of the sources of a replay are numbered for a ColorDecoder.
constexpr int64_t kColorApart = 1000;

// Where the ColorDecoders of a test wait while it is closed. Waits are bounded, so that a
// test gone wrong fails instead of hanging.
class DecodeGate {
public:
	// Nothing is decoded of the sources from that one on, counting from zero.
	void close(int64_t source) noexcept
	{
		const std::lock_guard lock(mutex_);
		closedFrom_ = source;
	}

	void open() noexcept
	{
		{
			const std::lock_guard lock(mutex_);
			closedFrom_.reset();
		}
		changed_.notify_all();
	}

	void pass(int64_t source) noexcept
	{
		std::unique_lock lock(mutex_);
		changed_.wait_for(lock, 10s, [&] { return !closedFrom_ || source < *closedFrom_; });
	}

	void given(int64_t source) noexcept
	{
		{
			const std::lock_guard lock(mutex_);
			++given_[static_cast<size_t>(source) % given_.size()];
		}
		changed_.notify_all();
	}

	// Waits until a player was given that many pictures of the source.
	bool untilGiven(int64_t source, int pictures)
	{
		std::unique_lock lock(mutex_);
		return changed_.wait_for(lock, 10s, [&] { return given_[static_cast<size_t>(source)] >= pictures; });
	}

private:
	std::mutex mutex_;
	std::condition_variable changed_;
	std::optional<int64_t> closedFrom_;
	std::array<int, 3> given_{};
};

// Decodes as a FakeDecoder does, into small pictures of one color for each source of the
// replay: red for the first one, then green and blue.
class ColorDecoder final : public PictureDecoder {
public:
	explicit ColorDecoder(DecodeGate &gate) : gate_(gate)
	{
		// In BT.709, limited range.
		constexpr std::array<std::array<uint8_t, 3>, 3> kYuv{{{63, 102, 240}, {173, 42, 26}, {32, 240, 118}}};
		for (size_t color = 0; color < kYuv.size(); ++color) {
			luma_[color].fill(kYuv[color][0]);
			for (size_t i = 0; i < chroma_[color].size(); ++i) {
				chroma_[color][i] = kYuv[color][1 + i % 2];
			}
		}
	}

	DecodeStatus open(VideoCodec codec, std::span<const uint8_t> config) noexcept override
	{
		return decoder_.open(codec, config);
	}

	DecodeStatus send(std::span<const uint8_t> data, int64_t pts, int64_t dts) noexcept override
	{
		gate_.pass(pts / kColorApart);
		return decoder_.send(data, pts, dts);
	}

	DecodeStatus receive(DecodedFrame &frame) noexcept override { return decoder_.receive(frame); }
	DecodeStatus flush() noexcept override { return decoder_.flush(); }
	void reset() noexcept override { decoder_.reset(); }
	void release(const DecodedFrame &frame) noexcept override { decoder_.release(frame); }
	void close() noexcept override { decoder_.close(); }

	std::optional<Picture> picture(const DecodedFrame &frame) const noexcept override
	{
		gate_.given(frame.pts / kColorApart);
		const auto color = static_cast<size_t>(frame.pts / kColorApart) % luma_.size();
		Picture picture;
		picture.width = kWidth;
		picture.height = kHeight;
		picture.matrix = tapeloop::decode::ColorMatrix::Bt709;
		picture.layout = tapeloop::decode::PixelLayout::Nv12;
		picture.planes = {luma_[color].data(), chroma_[color].data(), nullptr};
		picture.strides = {kWidth, kWidth, 0};
		return picture;
	}

private:
	static constexpr uint32_t kWidth = 64;
	static constexpr uint32_t kHeight = 36;

	DecodeGate &gate_;
	FakeDecoder decoder_{[](int64_t pts) { return pts % tapeloop::test::kGopLength == 0; }, 0};
	std::array<std::array<uint8_t, size_t{kWidth} * kHeight>, 3> luma_{};
	std::array<std::array<uint8_t, size_t{kWidth} * kHeight / 2>, 3> chroma_{};
};

// Notes, on the graphics thread, what each pass of libobs drew at that many pixels from
// the top and the left of the canvas, once per pass and whatever it was: 1, 2 or 3 for the
// source a picture of a ColorDecoder is of, i for an intro or outro, which the test pattern
// stands in for, and - for nothing. Unless told otherwise it looks near the corner, which a
// picture covers also where nothing fits it to the canvas.
class PassWatch {
public:
	explicit PassWatch(const SequencePlayer &sequence, uint32_t at = 8) : player_(*sequence.player()), at_(at)
	{
		obs_add_main_rendered_callback(rendered, this);
	}

	~PassWatch()
	{
		obs_remove_main_rendered_callback(rendered, this);
		obs_enter_graphics();
		gs_stagesurface_destroy(stage_);
		obs_leave_graphics();
	}

	PassWatch(const PassWatch &) = delete;
	PassWatch &operator=(const PassWatch &) = delete;
	PassWatch(PassWatch &&) = delete;
	PassWatch &operator=(PassWatch &&) = delete;

	// A letter for each pass so far.
	std::string drawn() const
	{
		const std::lock_guard lock(mutex_);
		return drawn_;
	}

	// Waits for the last pass to draw that.
	bool untilDrawn(char what)
	{
		std::unique_lock lock(mutex_);
		return changed_.wait_for(lock, 10s, [&] { return !drawn_.empty() && drawn_.back() == what; });
	}

	// Waits for that many passes in a row in which the player held a clip loaded after that
	// one, and returns what they drew, or nothing should they not come.
	std::string afterClip(uint64_t clip, size_t passes)
	{
		std::unique_lock lock(mutex_);
		after_ = clip;
		afterDrawn_.clear();
		changed_.wait_for(lock, 10s, [&] { return afterDrawn_.size() >= passes; });
		return afterDrawn_.size() >= passes ? afterDrawn_ : std::string();
	}

private:
	static void rendered(void *param) noexcept
	{
		auto &self = *static_cast<PassWatch *>(param);
		const char drawn = self.read();
		const uint64_t clip = self.player_.state().clip;
		{
			const std::lock_guard lock(self.mutex_);
			self.drawn_ += drawn;
			if (clip > self.after_) {
				self.afterDrawn_ += drawn;
			}
		}
		self.changed_.notify_all();
	}

	char read() noexcept
	{
		gs_texture_t *canvas = obs_get_main_texture();
		if (!stage_) {
			stage_ = gs_stagesurface_create(gs_texture_get_width(canvas), gs_texture_get_height(canvas),
							gs_texture_get_color_format(canvas));
		}
		gs_stage_texture(stage_, canvas);
		uint8_t *data = nullptr;
		uint32_t stride = 0;
		if (!gs_stagesurface_map(stage_, &data, &stride)) {
			return '?';
		}
		// BGRA, as the canvas of an 8-bit output is.
		const std::span<const uint8_t> pixel(data + size_t{at_} * stride + size_t{at_} * 4, 4);
		const int blue = pixel[0];
		const int green = pixel[1];
		const int red = pixel[2];
		gs_stagesurface_unmap(stage_);
		constexpr int kClear = 100;
		if (std::max({red, green, blue}) < 16) {
			return '-';
		}
		if (red > green + kClear && red > blue + kClear) {
			return '1';
		}
		if (green > red + kClear && green > blue + kClear) {
			return '2';
		}
		if (blue > red + kClear && blue > green + kClear) {
			return '3';
		}
		return 'i';
	}

	const tapeloop::obs::ReplayPlayer &player_;
	const uint32_t at_;
	// The graphics thread's.
	gs_stagesurf_t *stage_ = nullptr;
	mutable std::mutex mutex_;
	std::condition_variable changed_;
	std::string drawn_;
	uint64_t after_ = UINT64_MAX;
	std::string afterDrawn_;
};

// Gives the stand-in of an intro or outro something to draw.
void setSize(obs_source_t *media)
{
	const OBSDataAutoRelease settings = obs_data_create();
	obs_data_set_int(settings, "width", 320);
	obs_data_set_int(settings, "height", 180);
	obs_source_update(media, settings);
}

// Draws the replay source away from the canvas, as the mini player does.
void drawOffAir(obs_source_t *source)
{
	obs_enter_graphics();
	gs_texrender_t *target = gs_texrender_create(GS_BGRA, GS_ZS_NONE);
	if (gs_texrender_begin(target, 64, 36)) {
		obs_source_video_render(source);
		gs_texrender_end(target);
	}
	gs_texrender_destroy(target);
	obs_leave_graphics();
}

// Whether nothing was drawn at some pass between the first and the last that drew.
bool hasGap(const std::string &drawn)
{
	const size_t first = drawn.find_first_not_of('-');
	const size_t last = drawn.find_last_not_of('-');
	return first != std::string::npos && drawn.find('-', first) < last;
}

// Runs the UI thread's tasks until the condition holds, as OBS ticks on its own.
bool runUntil(const std::function<bool()> &condition)
{
	const auto deadline = std::chrono::steady_clock::now() + 10s;
	while (std::chrono::steady_clock::now() < deadline) {
		UiTasks::run();
		if (condition()) {
			return true;
		}
		std::this_thread::sleep_for(2ms);
	}
	return false;
}

// Sets how replays go on air, and waits for the store's look at the files of the intro and
// outro, which a replay does not wait for.
void setAir(SequencePlayer &sequence, const AirSettings &settings)
{
	sequence.setAir(settings);
	const AirComposition &air = sequence.air();
	REQUIRE(runUntil([&] {
		return (!settings.intro.present() || air.hasIntro() || !air.missingIntro().empty()) &&
		       (!settings.outro.present() || air.hasOutro() || !air.missingOutro().empty());
	}));
}

// Waits, without running the UI thread's tasks, until the player's state holds.
bool playerUntil(const SequencePlayer &sequence, const std::function<bool(const PlayerState &)> &condition)
{
	const auto deadline = std::chrono::steady_clock::now() + 10s;
	while (std::chrono::steady_clock::now() < deadline) {
		if (condition(sequence.player()->state())) {
			return true;
		}
		std::this_thread::sleep_for(2ms);
	}
	return false;
}

// Keeps the graphics thread waiting, and with it every tick, while it lives.
class TicksHeld {
public:
	TicksHeld()
	{
		obs_queue_task(OBS_TASK_GRAPHICS, hold, this, false);
		std::unique_lock lock(mutex_);
		changed_.wait(lock, [this] { return holding_; });
	}

	~TicksHeld()
	{
		std::unique_lock lock(mutex_);
		released_ = true;
		changed_.notify_all();
		changed_.wait(lock, [this] { return !holding_; });
	}

	TicksHeld(const TicksHeld &) = delete;
	TicksHeld &operator=(const TicksHeld &) = delete;
	TicksHeld(TicksHeld &&) = delete;
	TicksHeld &operator=(TicksHeld &&) = delete;

private:
	static void hold(void *param) noexcept
	{
		auto &self = *static_cast<TicksHeld *>(param);
		std::unique_lock lock(self.mutex_);
		self.holding_ = true;
		self.changed_.notify_all();
		self.changed_.wait(lock, [&] { return self.released_; });
		self.holding_ = false;
		self.changed_.notify_all();
	}

	std::mutex mutex_;
	std::condition_variable changed_;
	bool holding_ = false;
	bool released_ = false;
};

// Returns once libobs has run this many whole passes over the sources, as a task on the
// graphics thread runs after the sources' ticks of its pass.
void waitForPasses(int count)
{
	for (int i = 0; i <= count; ++i) {
		const TicksHeld held;
	}
}

// Keeps one tick waiting after the sequence's tick callbacks and ahead of the sources'
// ticks. libobs walks its tick callbacks oldest first, so this is made after the sequence.
class SourcesHeld {
public:
	SourcesHeld() { obs_add_tick_callback(tick, this); }

	~SourcesHeld()
	{
		{
			const std::lock_guard lock(mutex_);
			condition_ = nullptr;
		}
		release();
		obs_remove_tick_callback(tick, this);
	}

	SourcesHeld(const SourcesHeld &) = delete;
	SourcesHeld &operator=(const SourcesHeld &) = delete;
	SourcesHeld(SourcesHeld &&) = delete;
	SourcesHeld &operator=(SourcesHeld &&) = delete;

	// The next tick at which the condition holds waits for release(). Given during a hold,
	// it is first asked at the tick after the one held.
	void holdWhen(std::function<bool()> condition)
	{
		const std::lock_guard lock(mutex_);
		condition_ = std::move(condition);
	}

	bool waitHeld()
	{
		std::unique_lock lock(mutex_);
		return changed_.wait_for(lock, 10s, [this] { return holding_; });
	}

	void release()
	{
		std::unique_lock lock(mutex_);
		released_ = true;
		changed_.notify_all();
		changed_.wait(lock, [this] { return !holding_; });
	}

private:
	static void tick(void *param, float) noexcept
	{
		auto &self = *static_cast<SourcesHeld *>(param);
		std::unique_lock lock(self.mutex_);
		if (!self.condition_ || !self.condition_()) {
			return;
		}
		self.condition_ = nullptr;
		self.holding_ = true;
		self.released_ = false;
		self.changed_.notify_all();
		self.changed_.wait(lock, [&] { return self.released_; });
		self.holding_ = false;
		self.changed_.notify_all();
	}

	std::mutex mutex_;
	std::condition_variable changed_;
	std::function<bool()> condition_;
	bool holding_ = false;
	bool released_ = false;
};

// What a pass drew, by the color of the program near one of its corners, and the colors for
// the frames of an outro.
constexpr const char *kNothing = "nothing";
constexpr const char *kReplay = "the replay";
constexpr const char *kFirstFrame = "the outro's first frame";
constexpr const char *kLastFrame = "the outro's last frame";
constexpr uint32_t kFirstColor = 0xff0000ff;
constexpr uint32_t kLastColor = 0xffff0000;

const char *nameOf(bool red, bool green, bool blue)
{
	if (red && green && blue) {
		return kReplay;
	}
	if (green) {
		return "something else";
	}
	return red ? kFirstFrame : blue ? kLastFrame : kNothing;
}

// Runs libobs one pass at a time, and reads what each one drew on the program, once. Between
// two of them the graphics thread waits past the render. Made after the sequence, whose tick
// comes before the wait inside a pass.
class Passes {
public:
	enum class Corner { TopLeft, BottomRight };

	explicit Passes(Corner corner = Corner::TopLeft) : corner_(corner)
	{
		obs_add_main_render_callback(drawing, this);
		obs_add_main_rendered_callback(rendered, this);
		obs_add_tick_callback(ticked, this);
		waitAt(Point::Tick);
		toRendered();
	}

	~Passes()
	{
		{
			const std::lock_guard lock(mutex_);
			open_ = true;
		}
		changed_.notify_all();
		obs_remove_tick_callback(ticked, this);
		obs_remove_main_rendered_callback(rendered, this);
		obs_remove_main_render_callback(drawing, this);
		// A wait still queued has run after this.
		waitForPasses(0);
		obs_enter_graphics();
		gs_stagesurface_destroy(stage_);
		obs_leave_graphics();
	}

	Passes(const Passes &) = delete;
	Passes &operator=(const Passes &) = delete;
	Passes(Passes &&) = delete;
	Passes &operator=(Passes &&) = delete;

	// Runs a pass and returns what it drew. What is given runs inside it: the first past the
	// sequence's tick and ahead of the sources', the second past theirs and ahead of the
	// channels, with the graphics context held, so it may not enter it.
	std::string next(const std::function<void()> &inside, const std::function<void()> &beforeDrawing = {})
	{
		release();
		waitAt(Point::Tick);
		inside();
		if (beforeDrawing) {
			stopsToDraw_ = true;
			release();
			waitAt(Point::Drawing);
			beforeDrawing();
		}
		toRendered();
		const std::lock_guard lock(mutex_);
		return drawn_;
	}

private:
	enum class Point { None, Tick, Drawing, Rendered };

	void toRendered()
	{
		obs_queue_task(OBS_TASK_GRAPHICS, passed, this, false);
		release();
		waitAt(Point::Rendered);
	}

	void release()
	{
		{
			const std::lock_guard lock(mutex_);
			at_ = Point::None;
		}
		changed_.notify_all();
	}

	void waitAt(Point point)
	{
		std::unique_lock lock(mutex_);
		REQUIRE(changed_.wait_for(lock, 10s, [&] { return at_ == point; }));
	}

	void stopAt(Point point)
	{
		std::unique_lock lock(mutex_);
		if (open_) {
			return;
		}
		at_ = point;
		changed_.notify_all();
		changed_.wait(lock, [this] { return open_ || at_ == Point::None; });
	}

	static void ticked(void *param, float) noexcept { static_cast<Passes *>(param)->stopAt(Point::Tick); }
	static void passed(void *param) noexcept { static_cast<Passes *>(param)->stopAt(Point::Rendered); }

	static void drawing(void *param, uint32_t, uint32_t) noexcept
	{
		auto &self = *static_cast<Passes *>(param);
		if (self.stopsToDraw_.exchange(false)) {
			self.stopAt(Point::Drawing);
		}
	}

	static void rendered(void *param) noexcept
	{
		auto &self = *static_cast<Passes *>(param);
		gs_texture_t *program = obs_get_main_texture();
		const gs_color_format format = gs_texture_get_color_format(program);
		const uint32_t width = gs_texture_get_width(program);
		const uint32_t height = gs_texture_get_height(program);
		if (!self.stage_) {
			self.stage_ = gs_stagesurface_create(width, height, format);
		}
		gs_stage_texture(self.stage_, program);
		uint8_t *data = nullptr;
		uint32_t stride = 0;
		const char *drawn = "unread";
		if (gs_stagesurface_map(self.stage_, &data, &stride)) {
			const bool topLeft = self.corner_ == Corner::TopLeft;
			const size_t x = topLeft ? 8 : width - 8;
			const size_t y = topLeft ? 8 : height - 8;
			const uint8_t *pixel = data + y * stride + x * 4;
			const bool redFirst = format == GS_RGBA;
			drawn = nameOf(pixel[redFirst ? 0 : 2] > 128, pixel[1] > 128, pixel[redFirst ? 2 : 0] > 128);
			gs_stagesurface_unmap(self.stage_);
		}
		const std::lock_guard lock(self.mutex_);
		self.drawn_ = drawn;
	}

	std::mutex mutex_;
	std::condition_variable changed_;
	Point at_ = Point::None;
	bool open_ = false;
	const char *drawn_ = "unread";
	std::atomic<bool> stopsToDraw_{false};
	const Corner corner_;
	// The graphics thread's, until no pass can reach it.
	gs_stagesurf_t *stage_ = nullptr;
};

// Counts the UI tasks queued between a tick and the pass that follows it, where a cut has
// that pass drawn out of place. Made before the sequence, for its tick to come first, and
// right only while nothing runs those tasks between the two.
class TasksMidPass {
public:
	TasksMidPass()
	{
		obs_add_tick_callback(tick, this);
		obs_add_main_render_callback(render, this);
	}

	~TasksMidPass()
	{
		obs_remove_main_render_callback(render, this);
		obs_remove_tick_callback(tick, this);
	}

	TasksMidPass(const TasksMidPass &) = delete;
	TasksMidPass &operator=(const TasksMidPass &) = delete;
	TasksMidPass(TasksMidPass &&) = delete;
	TasksMidPass &operator=(TasksMidPass &&) = delete;

	size_t value() const noexcept { return count_; }

private:
	static void tick(void *param, float) noexcept
	{
		static_cast<TasksMidPass *>(param)->before_ = UiTasks::pending();
	}

	static void render(void *param, uint32_t, uint32_t) noexcept
	{
		auto &self = *static_cast<TasksMidPass *>(param);
		self.count_ += UiTasks::pending() - self.before_;
	}

	// The graphics thread only.
	size_t before_ = 0;
	std::atomic<size_t> count_{0};
};

// The source on air once the player has its clip and plays it.
std::string playing(SequencePlayer &sequence)
{
	const uint64_t token = sequence.state().token();
	REQUIRE(sequence.state().phase() == AirPhase::Source);
	REQUIRE(playerUntil(sequence, [](const PlayerState &state) { return state.loaded && state.playing; }));
	CHECK(sequence.state().token() == token);
	return std::string(sequence.state().source());
}

// Whether, with nothing on air, the sequence comes to cue that source of the replay, and the
// player to hold a clip loaded after the one given, paused on its first frame at real time.
// A cue after another source took the channel comes with the UI task that says so.
bool cuedOn(const SequencePlayer &sequence, uint64_t replay, std::string_view source, uint64_t after = 0)
{
	if (!runUntil([&] {
		    return sequence.state().phase() == AirPhase::Live && sequence.cuedReplay() == replay &&
			   sequence.cuedSource() == source;
	    })) {
		return false;
	}
	return playerUntil(sequence, [&](const PlayerState &state) {
		return state.clip > after && state.loaded && !state.playing && state.frame == 0 && state.rate == 1000;
	});
}

std::vector<std::string> keysOf(const SequencePlayer &sequence)
{
	std::vector<std::string> keys;
	for (const SequenceEntry &entry : sequence.state().sequence().entries()) {
		keys.push_back(entry.sourceKey + (entry.shown ? "" : "-"));
	}
	return keys;
}

const char *fadeName(void *) noexcept
{
	return "Tapeloop test fade";
}

void *createFade(obs_data_t *, obs_source_t *source) noexcept
{
	return source;
}

void destroyFade(void *) noexcept {}

void renderFade(void *data, gs_effect_t *) noexcept
{
	obs_transition_video_render(static_cast<obs_source_t *>(data), nullptr);
}

float fadeFrom(void *, float t) noexcept
{
	return 1.0f - t;
}

float fadeTo(void *, float t) noexcept
{
	return t;
}

bool renderFadeAudio(void *data, uint64_t *time, obs_source_audio_mix *audio, uint32_t mixers, size_t channels,
		     size_t sampleRate) noexcept
{
	return obs_transition_audio_render(static_cast<obs_source_t *>(data), time, audio, mixers, channels, sampleRate,
					   fadeFrom, fadeTo);
}

// Stands in for OBS's fade, which the harness does not load: it draws nothing while it
// runs and stops once its time is up, as OBS's own transitions do.
void registerFade()
{
	obs_source_info info = {};
	info.id = "fade_transition";
	info.type = OBS_SOURCE_TYPE_TRANSITION;
	info.get_name = fadeName;
	info.create = createFade;
	info.destroy = destroyFade;
	info.video_render = renderFade;
	info.audio_render = renderFadeAudio;
	obs_register_source(&info);
}

constexpr const char *kStingerId = "tapeloop_test_stinger";

// Stands in for how OBS's stinger gets its length, which the harness does not load. Its
// setup is in its update, which libobs defers to the next tick, and makes the media its
// "media_ms" and "open_after_ms" settings say. On starting, it asks that media its length
// and adds a quarter of a second, and without the media it has no length at all.
struct Stinger {
	obs_source_t *source = nullptr;
	OBSSourceAutoRelease media;
	std::atomic<bool> running{false};
};

const char *stingerName(void *) noexcept
{
	return "Tapeloop test stinger";
}

void *createStinger(obs_data_t *, obs_source_t *source) noexcept
{
	auto *stinger = new (std::nothrow) Stinger;
	if (stinger) {
		stinger->source = source;
		obs_transition_enable_fixed(source, true, 0);
		obs_source_update(source, nullptr);
	}
	return stinger;
}

void destroyStinger(void *data) noexcept
{
	delete static_cast<Stinger *>(data);
}

void updateStinger(void *data, obs_data_t *settings) noexcept
{
	auto &stinger = *static_cast<Stinger *>(data);
	if (!obs_data_has_user_value(settings, "media_ms")) {
		return;
	}
	const OBSDataAutoRelease media = obs_data_create();
	obs_data_set_int(media, "duration_ms", obs_data_get_int(settings, "media_ms"));
	obs_data_set_int(media, "open_after_ms", obs_data_get_int(settings, "open_after_ms"));
	stinger.media = obs_source_create_private(kMediaStandInId, "stinger media", media);
}

void startStinger(void *data) noexcept
{
	auto &stinger = *static_cast<Stinger *>(data);
	if (!stinger.media) {
		return;
	}
	if (stinger.running) {
		obs_source_media_restart(stinger.media);
		return;
	}
	const int64_t length = obs_source_media_get_duration(stinger.media);
	obs_transition_enable_fixed(stinger.source, true, static_cast<uint32_t>(length) + 250);
	obs_source_add_active_child(stinger.source, stinger.media);
	stinger.running = true;
}

void stopStinger(void *data) noexcept
{
	auto &stinger = *static_cast<Stinger *>(data);
	if (stinger.media) {
		obs_source_remove_active_child(stinger.source, stinger.media);
	}
	stinger.running = false;
}

void enumStingerActive(void *data, obs_source_enum_proc_t callback, void *param) noexcept
{
	const auto &stinger = *static_cast<Stinger *>(data);
	if (stinger.media && stinger.running) {
		callback(stinger.source, stinger.media, param);
	}
}

void enumStingerAll(void *data, obs_source_enum_proc_t callback, void *param) noexcept
{
	const auto &stinger = *static_cast<Stinger *>(data);
	if (stinger.media) {
		callback(stinger.source, stinger.media, param);
	}
}

void renderStinger(void *data, gs_effect_t *) noexcept
{
	obs_transition_video_render(static_cast<Stinger *>(data)->source, nullptr);
}

bool renderStingerAudio(void *data, uint64_t *time, obs_source_audio_mix *audio, uint32_t mixers, size_t channels,
			size_t sampleRate) noexcept
{
	return obs_transition_audio_render(static_cast<Stinger *>(data)->source, time, audio, mixers, channels,
					   sampleRate, fadeFrom, fadeTo);
}

void registerStinger()
{
	obs_source_info info = {};
	info.id = kStingerId;
	info.type = OBS_SOURCE_TYPE_TRANSITION;
	info.get_name = stingerName;
	info.create = createStinger;
	info.destroy = destroyStinger;
	info.update = updateStinger;
	info.video_render = renderStinger;
	info.audio_render = renderStingerAudio;
	info.enum_active_sources = enumStingerActive;
	info.enum_all_sources = enumStingerAll;
	info.transition_start = startStinger;
	info.transition_stop = stopStinger;
	obs_register_source(&info);
}

// Counts a signal of a source, which it keeps until it goes.
class SignalCount {
public:
	SignalCount(obs_source_t *source, const char *signal) : source_(obs_source_get_ref(source)), signal_(signal)
	{
		signal_handler_connect(obs_source_get_signal_handler(source_), signal_, count, this);
	}

	~SignalCount() { signal_handler_disconnect(obs_source_get_signal_handler(source_), signal_, count, this); }

	SignalCount(const SignalCount &) = delete;
	SignalCount &operator=(const SignalCount &) = delete;
	SignalCount(SignalCount &&) = delete;
	SignalCount &operator=(SignalCount &&) = delete;

	int value() const noexcept { return count_.load(); }

private:
	static void count(void *data, calldata_t *) noexcept { ++static_cast<SignalCount *>(data)->count_; }

	OBSSourceAutoRelease source_;
	const char *signal_;
	std::atomic<int> count_{0};
};

// What the replay's channel holds, empty for nothing.
std::string channelName()
{
	const OBSSourceAutoRelease source = obs_get_output_source(kAirChannel);
	return source ? std::string(obs_source_get_name(source)) : std::string();
}

// What the channel shows: the part a transition on it goes to or holds.
std::string shownName()
{
	const OBSSourceAutoRelease source = obs_get_output_source(kAirChannel);
	if (!source) {
		return {};
	}
	if (obs_source_get_type(source) != OBS_SOURCE_TYPE_TRANSITION) {
		return obs_source_get_name(source);
	}
	const OBSSourceAutoRelease shown = obs_transition_get_active_source(source);
	return shown ? std::string(obs_source_get_name(shown)) : std::string();
}

std::string idOnChannel()
{
	const OBSSourceAutoRelease source = obs_get_output_source(kAirChannel);
	return source ? std::string(obs_source_get_unversioned_id(source)) : std::string();
}

int64_t markerOnChannel()
{
	const OBSSourceAutoRelease source = obs_get_output_source(kAirChannel);
	if (!source) {
		return -1;
	}
	const OBSDataAutoRelease settings = obs_source_get_settings(source);
	return obs_data_get_int(settings, "marker");
}

// How far the transition on the channel has gone, from 0 to 1.
float timeOnChannel()
{
	const OBSSourceAutoRelease source = obs_get_output_source(kAirChannel);
	return source ? obs_transition_get_time(source) : 1.0f;
}

// A file for an intro or outro, which the stand-ins of OBS's media and image sources
// never read.
std::string fileIn(const TempDirectory &folder, const char *name)
{
	const std::filesystem::path path = folder.path() / name;
	std::ofstream(path) << "unread";
	return path.string();
}

// A video that is there and that the stand-in of OBS's media source cannot play. Put in
// place of a file already made, it counts from the next time its source is made.
std::string unplayableFileIn(const TempDirectory &folder, const char *name)
{
	const std::filesystem::path path = folder.path() / name;
	std::ofstream(path) << tapeloop::test::kUnplayableFile;
	return path.string();
}

// How long until the stand-in of OBS's media source has its file open, waited for when it
// is no time.
void openAfter(obs_source_t *media, int64_t milliseconds)
{
	const OBSDataAutoRelease settings = obs_data_create();
	obs_data_set_int(settings, "open_after_ms", milliseconds);
	obs_source_update(media, settings);
	const bool open = milliseconds == 0;
	REQUIRE(runUntil([&] { return (obs_source_media_get_time(media) > 0) == open; }));
}

// The length the stand-in of OBS's media source gives.
void setLength(obs_source_t *media, int64_t milliseconds)
{
	const OBSDataAutoRelease settings = obs_data_create();
	obs_data_set_int(settings, "duration_ms", milliseconds);
	obs_source_update(media, settings);
}

class Catalog final : public TransitionCatalog {
public:
	std::optional<TransitionTemplate> find(const std::string &name) const override
	{
		if (takesChannel) {
			obs_set_output_source(kAirChannel, takesChannel);
		}
		if (name == "Swipe") {
			return TransitionTemplate{"fade_transition", R"({"marker": 7})"};
		}
		if (name == "Ghost") {
			return TransitionTemplate{"ghost_transition", "{}"};
		}
		if (name == "Stinger") {
			return TransitionTemplate{kStingerId, stinger};
		}
		return std::nullopt;
	}

	std::vector<std::string> names() const override { return {"Swipe", "Ghost"}; }

	// The settings of the user's stinger, which the user may edit in OBS.
	std::string stinger = "{}";
	// Takes the replay's channel, as another plugin may at any moment, when a transition is
	// looked up: during a Put on air, once that has found the channel free.
	obs_source_t *takesChannel = nullptr;
};

// Runs the UI thread's tasks for a while, failing should the condition stop holding.
bool holdsFor(std::chrono::milliseconds time, const std::function<bool()> &condition)
{
	const auto deadline = std::chrono::steady_clock::now() + time;
	while (std::chrono::steady_clock::now() < deadline) {
		UiTasks::run();
		if (!condition()) {
			return false;
		}
		std::this_thread::sleep_for(2ms);
	}
	return true;
}

// A sequence and a replay long enough to stay on air, for a test to set up as it needs. The
// replay cuts on air and off unless the test registers the fade first.
struct AirSetup {
	explicit AirSetup(ReplayPlayer::DecoderFactory decoders = {}, std::chrono::milliseconds outroWait = kOutroWait)
	{
		registerReplaySource(std::move(decoders));
		sequence.emplace(library, store, outroWait);
		REQUIRE(sequence->player());
	}

	~AirSetup()
	{
		sequence.reset();
		obs_wait_for_destroy_queue();
	}

	AirSetup(const AirSetup &) = delete;
	AirSetup &operator=(const AirSetup &) = delete;
	AirSetup(AirSetup &&) = delete;
	AirSetup &operator=(AirSetup &&) = delete;

	void putOnAir() { REQUIRE(sequence->putOnAir(captured.id())); }
	AirPhase phase() const { return sequence->state().phase(); }
	bool leaving() const { return sequence->air().leaving(); }

	const UiTasks ui;
	const TempDirectory folder;
	ReplayLibrary library;
	ReplayStore store;
	const Captured captured{library, {"a"}, 120};
	std::optional<SequencePlayer> sequence;
};

// Stores a replay with these sources, changes its index as a file made by hand could have it,
// and cues it.
void pickEdited(AirSetup &setup, const std::vector<std::string> &keys,
		const std::function<void(ReplayIndex &index)> &edit)
{
	std::vector<tapeloop::CaptureSource> sources;
	for (const std::string &key : keys) {
		sources.push_back(sourceOf(key, makeGops(2)));
	}
	const std::filesystem::path manifest =
		tapeloop::ReplayWriter().write(captureOf(setup.folder.path(), std::move(sources), "edited")).manifest;
	std::optional<ReplayIndex> index = tapeloop::test::readManifest(manifest);
	REQUIRE(index);
	std::vector<std::filesystem::path> segments;
	for (const tapeloop::StoredSource &source : index->sources) {
		segments.push_back(tapeloop::segmentPath(manifest, source, source.gops.front().segment));
	}
	edit(*index);
	// A segment's file is named after the key and the segment.
	for (size_t i = 0; i < segments.size(); ++i) {
		const tapeloop::StoredSource &source = index->sources[i];
		const std::filesystem::path named =
			tapeloop::segmentPath(manifest, source, source.gops.front().segment);
		if (!std::filesystem::exists(named)) {
			std::filesystem::copy_file(segments[i], named);
		}
	}
	const std::vector<uint8_t> bytes = tapeloop::encodeManifest(*index, {});
	std::ofstream(manifest, std::ios::binary | std::ios::trunc)
		.write(reinterpret_cast<const char *>(bytes.data()), static_cast<std::streamsize>(bytes.size()));

	const uint64_t reads = setup.store.readsDone();
	const uint64_t id = addFound(setup.library, manifest);
	REQUIRE(setup.library.pick(id));
	setup.sequence->cueCurrent();
	REQUIRE(waitFor([&] { return setup.store.readsDone() > reads; }, 10s));
	setup.sequence->cueCurrent();
	REQUIRE(tapeloop::test::readManifest(manifest));
}

// A store whose jobs a capture before the test's holds up, as a disk that falls behind.
struct HeldStore {
	explicit HeldStore(const TempDirectory &folder)
	{
		{
			Gops gops = makeGops(2, 5000);
			gops.back() = stall.hold(gops.back());
			store.write(captureOf(folder.path(), {sourceOf("b", gops)}, "held"));
		}
		stall.waitReached();
	}

	tapeloop::ReplayStore store;
	tapeloop::test::StoreStall stall;
};

// Stands in for the frontend, which the harness does not load.
class EventHost final : public CaptureHost {
public:
	bool streamingActive() const override { return false; }
	bool recordingActive() const override { return false; }
	void requestSave() override {}
	std::string recordingFolder() const override { return {}; }
	std::string sceneCollectionName() const override { return "Tests"; }
	void buffersStopped() override { ++stops; }
	uint64_t replayPlaying() const override { return 0; }

	int stops = 0;
};

// A replay with an outro on air, and a manager with no buffers, to answer an event.
struct EventSetup : AirSetup {
	EventSetup()
	{
		settings.air.outro = {AirMediaKind::Image, fileIn(folder, "outro.png"), 20000ms};
		// No such source, of the length libobs reads whatever the key's size.
		settings.sources["00000000-0000-0000-0000-000000000000"].selected = true;
		manager.setSettings(settings);
		setAir(*sequence, settings.air);
		putOnAir();
		REQUIRE(phase() == AirPhase::Source);
		REQUIRE(sequence->air().hasOutro());
	}

	void answer(AirEvent event) { handleAirEvent(event, *sequence, manager); }

	// Off air at once, with no outro and no way back.
	void checkCut() const
	{
		CHECK(phase() == AirPhase::Live);
		CHECK_FALSE(sequence->air().onAir());
		CHECK(channelName().empty());
	}

	tapeloop::BufferSettings settings;
	EventHost host;
	CaptureManager manager{host};
};

// A sequence, and a replay found on disk as a server that does not answer leaves it: whoever
// opens its manifest waits until the test lets it go.
struct SlowSetup : AirSetup {
	// Picks the replay, as the dock does, and returns once the store is reading it.
	void pickFound()
	{
		REQUIRE(library.pick(found));
		sequence->cueCurrent();
		REQUIRE(HeldRead::waitAsked());
		CHECK(store.readsDone() == 0);
	}

	const std::filesystem::path manifest =
		tapeloop::ReplayWriter().write(captureOf(folder.path(), {sourceOf("a", makeGops(120))})).manifest;
	const uint64_t found = addFound(library, manifest);
	const HeldRead slow{manifest};
};

// A sequence whose sources a ColorDecoder draws, and a replay of three of them found on disk,
// whose manifest nobody reads until the test lets it go.
struct ColorSetup {
	explicit ColorSetup(std::chrono::milliseconds outroWait = kOutroWait)
	{
		registerReplaySource([this](bool) { return std::make_unique<ColorDecoder>(gate); });
		registerFade();
		sequence.emplace(library, store, outroWait);
		REQUIRE(sequence->player());
	}

	~ColorSetup()
	{
		// The player waits for its read as it goes.
		HeldRead::letGo();
		gate.open();
		sequence.reset();
		obs_wait_for_destroy_queue();
	}

	ColorSetup(const ColorSetup &) = delete;
	ColorSetup &operator=(const ColorSetup &) = delete;
	ColorSetup(ColorSetup &&) = delete;
	ColorSetup &operator=(ColorSetup &&) = delete;

	// Picks the replay, as the dock does, and returns once the store is reading it.
	void pickFound()
	{
		REQUIRE(library.pick(found));
		sequence->cueCurrent();
		REQUIRE(HeldRead::waitAsked());
	}

	// Lets go of the read the store is at, and has the UI thread told that it ended.
	void endRead()
	{
		const uint64_t before = store.readsDone();
		HeldRead::letGo();
		REQUIRE(waitFor([&] { return store.readsDone() > before; }, 10s));
		waitForPasses(2);
		REQUIRE(UiTasks::run() > 0);
	}

	// Of the clip the player holds, once a tick has seen it.
	uint64_t clip() const
	{
		waitForPasses(1);
		return sequence->player()->state().clip;
	}

	DecodeGate gate;
	const UiTasks ui;
	const TempDirectory folder;
	ReplayLibrary library;
	ReplayStore store;
	const std::filesystem::path manifest =
		tapeloop::ReplayWriter()
			.write(captureOf(folder.path(),
					 {sourceOf("a", makeGops(120)), sourceOf("b", makeGops(120, kColorApart)),
					  sourceOf("c", makeGops(120, 2 * kColorApart))}))
			.manifest;
	const uint64_t found = addFound(library, manifest, {"a", "b", "c"});
	std::optional<SequencePlayer> sequence;
	const HeldRead slow{manifest};
};

// OBS's program: its transition on channel 0, showing a scene.
struct ProgramSetup : EventSetup {
	ProgramSetup()
	{
		REQUIRE(scene);
		REQUIRE(transition);
		obs_transition_set(transition, scene);
		obs_set_output_source(0, transition);
	}

	~ProgramSetup() { obs_set_output_source(0, nullptr); }

	ProgramSetup(const ProgramSetup &) = delete;
	ProgramSetup &operator=(const ProgramSetup &) = delete;
	ProgramSetup(ProgramSetup &&) = delete;
	ProgramSetup &operator=(ProgramSetup &&) = delete;

	// Runs the transition to its end, where OBS says it stopped.
	void runTo(obs_source_t *target)
	{
		const SignalCount stops(transition, "transition_video_stop");
		REQUIRE(obs_transition_start(transition, OBS_TRANSITION_MODE_AUTO, 1, target));
		REQUIRE(waitFor([&] { return stops.value() > 0; }, 10s));
		answer(AirEvent::ProgramTransitionStopped);
	}

	void checkStillOn() const
	{
		CHECK(phase() == AirPhase::Source);
		CHECK(sequence->air().onAir());
		CHECK_FALSE(channelName().empty());
	}

	const OBSSourceAutoRelease scene = obs_source_create_private(tapeloop::test::kTestPatternId, "Scene", nullptr);
	const OBSSourceAutoRelease transition = obs_source_create_private("fade_transition", "Program", nullptr);
};

// Whether a source was active at every change of the replay's channel, which libobs signals
// before it activates what comes on or lets go of what goes off.
class ActiveAtChange {
public:
	explicit ActiveAtChange(obs_source_t *source) : source_(source)
	{
		signal_handler_connect(obs_get_signal_handler(), "channel_change", changed, this);
	}

	~ActiveAtChange() { signal_handler_disconnect(obs_get_signal_handler(), "channel_change", changed, this); }

	ActiveAtChange(const ActiveAtChange &) = delete;
	ActiveAtChange &operator=(const ActiveAtChange &) = delete;
	ActiveAtChange(ActiveAtChange &&) = delete;
	ActiveAtChange &operator=(ActiveAtChange &&) = delete;

	int changes() const noexcept { return changes_.load(); }
	bool active() const noexcept { return active_.load(); }

private:
	static void changed(void *data, calldata_t *call) noexcept
	{
		if (calldata_int(call, "channel") != kAirChannel) {
			return;
		}
		auto &self = *static_cast<ActiveAtChange *>(data);
		++self.changes_;
		if (!obs_source_active(self.source_)) {
			self.active_ = false;
		}
	}

	obs_source_t *source_;
	std::atomic<int> changes_{0};
	std::atomic<bool> active_{true};
};

// The parts fill the canvas whatever their size, keeping their shape.
void checkTransitionOnChannelFits()
{
	const OBSSourceAutoRelease transition = obs_get_output_source(kAirChannel);
	REQUIRE(transition);
	REQUIRE(obs_source_get_type(transition) == OBS_SOURCE_TYPE_TRANSITION);
	obs_video_info video = {};
	REQUIRE(obs_get_video_info(&video));
	uint32_t width = 0;
	uint32_t height = 0;
	obs_transition_get_size(transition, &width, &height);
	CHECK(width == video.base_width);
	CHECK(height == video.base_height);
	CHECK(obs_transition_get_scale_type(transition) == OBS_TRANSITION_SCALE_ASPECT);
	CHECK(obs_transition_get_alignment(transition) == OBS_ALIGN_CENTER);
}

bool listPublic(void *param, obs_source_t *source) noexcept
{
	if (!obs_obj_is_private(source)) {
		static_cast<std::vector<std::string> *>(param)->push_back(std::string("public ") +
									  obs_source_get_name(source));
	}
	return true;
}

bool listInput(void *param, obs_source_t *source) noexcept
{
	static_cast<std::vector<std::string> *>(param)->push_back(std::string("input ") + obs_source_get_name(source));
	return true;
}

bool listSceneItem(obs_scene_t *scene, obs_sceneitem_t *item, void *param) noexcept
{
	static_cast<std::vector<std::string> *>(param)->push_back(
		std::string("item ") + obs_source_get_name(obs_scene_get_source(scene)) + " " +
		obs_source_get_name(obs_sceneitem_get_source(item)));
	return true;
}

bool listScene(void *param, obs_source_t *source) noexcept
{
	static_cast<std::vector<std::string> *>(param)->push_back(std::string("scene ") + obs_source_get_name(source));
	obs_scene_enum_items(obs_scene_from_source(source), listSceneItem, param);
	return true;
}

// What OBS's lists show: every public object, the scenes and what they hold, the inputs, and
// the program, each with a word that says which list it is from.
std::vector<std::string> listsOfObs()
{
	std::vector<std::string> lists;
	obs_enum_all_sources(listPublic, &lists);
	obs_enum_scenes(listScene, &lists);
	obs_enum_sources(listInput, &lists);
	const OBSSourceAutoRelease program = obs_get_output_source(0);
	lists.push_back(std::string("program ") + (program ? obs_source_get_name(program) : ""));
	std::sort(lists.begin(), lists.end());
	return lists;
}

} // namespace

TEST_CASE_METHOD(ObsFixture, "a sequence plays the shown sources of a replay in list order, then goes back to live",
		 "[obs][sequence]")
{
	registerReplaySource({});
	const UiTasks ui;
	ReplayLibrary library;
	ReplayStore store;
	std::optional<SequencePlayer> sequence(std::in_place, library, store);
	REQUIRE(sequence->source());
	REQUIRE(sequence->player());

	// Clips of a sixth of a second, which play out by themselves.
	const Captured captured(library, {"b", "a", "c", "d"}, 2);
	sequence->setEntries({{"c", true}, {"d", false}, {"a", true}});
	REQUIRE(sequence->putOnAir(captured.id()));
	// The source the list did not have joins it at the end, shown.
	CHECK(keysOf(*sequence) == std::vector<std::string>{"c", "d-", "a", "b"});

	std::vector<std::string> order;
	uint64_t token = 0;
	REQUIRE(runUntil([&] {
		if (sequence->state().token() != token) {
			token = sequence->state().token();
			if (sequence->state().phase() == AirPhase::Source) {
				order.push_back(std::string(sequence->state().source()));
			}
		}
		return sequence->state().phase() == AirPhase::Live;
	}));
	CHECK(order == std::vector<std::string>{"c", "a", "b"});
	// Back to live, the replay, still the current one, is cued on the first source it shows.
	CHECK(cuedOn(*sequence, captured.id(), "c"));

	// Another goes on air from the start of the list.
	REQUIRE(sequence->putOnAir(captured.id()));
	CHECK(sequence->state().source() == "c");
	sequence.reset();
	obs_wait_for_destroy_queue();
}

TEST_CASE_METHOD(ObsFixture, "a sequence follows the list as it changes while a replay plays", "[obs][sequence]")
{
	registerReplaySource({});
	const UiTasks ui;
	ReplayLibrary library;
	ReplayStore store;
	std::optional<SequencePlayer> sequence(std::in_place, library, store);
	REQUIRE(sequence->player());

	// Clips of ten seconds, which move on only when told.
	const Captured captured(library, {"a", "b", "c", "d"}, 120);
	sequence->setEntries({{"a", true}, {"b", true}, {"c", true}, {"d", true}});
	REQUIRE(sequence->putOnAir(captured.id()));
	CHECK(playing(*sequence) == "a");

	REQUIRE(sequence->move(3, 1));
	REQUIRE(sequence->setShown("b", false));
	CHECK(keysOf(*sequence) == std::vector<std::string>{"a", "d", "b-", "c"});
	CHECK(playing(*sequence) == "a");
	sequence->skip();
	CHECK(playing(*sequence) == "d");

	REQUIRE(sequence->setShown("b", true));
	// Shown above the source on air, it waits for the next replay.
	REQUIRE(sequence->move(2, 0));
	CHECK(keysOf(*sequence) == std::vector<std::string>{"b", "a", "d", "c"});
	CHECK(playing(*sequence) == "d");

	// Hiding the source on air ends it at once.
	REQUIRE(sequence->setShown("d", false));
	CHECK(playing(*sequence) == "c");

	// So does a list without it; nothing followed it, so the replay is over.
	sequence->setEntries({{"b", true}, {"a", true}, {"d", false}});
	CHECK(sequence->state().phase() == AirPhase::Live);
	CHECK(cuedOn(*sequence, captured.id(), "b"));
	CHECK_FALSE(sequence->setShown("c", true));

	sequence.reset();
	obs_wait_for_destroy_queue();
}

TEST_CASE_METHOD(ObsFixture, "a sequence keeps the speed for the next source and plays it forward", "[obs][sequence]")
{
	registerReplaySource({});
	const UiTasks ui;
	ReplayLibrary library;
	ReplayStore store;
	std::optional<SequencePlayer> sequence(std::in_place, library, store);
	REQUIRE(sequence->player());

	const Captured captured(library, {"a", "b", "c"}, 120);
	REQUIRE(sequence->putOnAir(captured.id()));
	CHECK(playing(*sequence) == "a");
	CHECK(sequence->player()->state().rate == 1000);

	sequence->player()->faster();
	sequence->player()->reverse();
	REQUIRE(playerUntil(*sequence, [](const PlayerState &state) { return state.rate == -2000; }));
	sequence->skip();
	CHECK(playing(*sequence) == "b");
	REQUIRE(playerUntil(*sequence, [](const PlayerState &state) { return state.rate == 2000; }));

	sequence->player()->slower();
	sequence->player()->slower();
	REQUIRE(playerUntil(*sequence, [](const PlayerState &state) { return state.rate == 750; }));
	sequence->skip();
	CHECK(playing(*sequence) == "c");
	REQUIRE(playerUntil(*sequence, [](const PlayerState &state) { return state.rate == 750; }));

	// Each replay starts at real time.
	sequence->takeOffAir();
	REQUIRE(sequence->putOnAir(captured.id()));
	CHECK(playing(*sequence) == "a");
	REQUIRE(playerUntil(*sequence, [](const PlayerState &state) { return state.rate == 1000; }));

	sequence.reset();
	obs_wait_for_destroy_queue();
}

TEST_CASE_METHOD(ObsFixture, "a speed given in the frame of a skip or an end carries to the next source",
		 "[obs][sequence]")
{
	registerReplaySource({});
	const UiTasks ui;
	ReplayLibrary library;
	ReplayStore store;
	std::optional<SequencePlayer> sequence(std::in_place, library, store);
	REQUIRE(sequence->player());

	const Captured longer(library, {"a", "b"}, 120);
	REQUIRE(sequence->putOnAir(longer.id()));
	CHECK(playing(*sequence) == "a");
	uint64_t clip = sequence->player()->state().clip;
	{
		const TicksHeld held;
		sequence->player()->faster();
		sequence->skip();
	}
	CHECK(sequence->state().source() == "b");
	REQUIRE(playerUntil(*sequence, [&](const PlayerState &state) { return state.clip != clip; }));
	CHECK(sequence->player()->state().rate == 2000);

	// Clips of a sixth of a second, which play out by themselves; the end waits for the
	// UI thread, and the speed is given before it gets there.
	sequence->takeOffAir();
	const Captured shorter(library, {"a", "b"}, 2);
	REQUIRE(sequence->putOnAir(shorter.id()));
	REQUIRE(playerUntil(*sequence, [&](const PlayerState &state) {
		clip = state.clip;
		return state.ended;
	}));
	REQUIRE(waitFor([] { return UiTasks::pending() > 0; }, 10s));
	{
		const TicksHeld held;
		sequence->player()->faster();
		CHECK(UiTasks::run() == 1);
	}
	CHECK(sequence->state().source() == "b");
	REQUIRE(playerUntil(*sequence, [&](const PlayerState &state) { return state.clip != clip; }));
	CHECK(sequence->player()->state().rate == 2000);

	sequence.reset();
	obs_wait_for_destroy_queue();
}

TEST_CASE_METHOD(ObsFixture, "a replay on air draws on every pass from its first source to the way back",
		 "[obs][sequence][air]")
{
	DecodeGate gate;
	registerReplaySource([&gate](bool) { return std::make_unique<ColorDecoder>(gate); });
	const UiTasks ui;
	const TempDirectory folder;
	ReplayLibrary library;
	const Captured captured(library, {"a", "b", "c"}, 120, kColorApart);
	ReplayStore store;
	std::optional<SequencePlayer> sequence(std::in_place, library, store);
	REQUIRE(sequence->player());
	AirSettings air;
	air.outro = {AirMediaKind::Image, fileIn(folder, "outro.png"), 200ms};
	setAir(*sequence, air);
	setSize(sequence->air().partSource(AirPhase::Outro));
	std::optional<PassWatch> passes(std::in_place, *sequence);

	REQUIRE(sequence->putOnAir(captured.id()));
	REQUIRE(passes->untilDrawn('1'));
	const uint64_t first = sequence->player()->state().clip;

	// The next source takes its time to decode, as on a loaded machine.
	gate.close(1);
	char next = '2';
	SECTION("as a source ends")
	{
		sequence->player()->seek(captured.lastFrame() - 50ms);
		REQUIRE(runUntil([&] { return sequence->state().source() == "b"; }));
	}
	SECTION("as a source is skipped")
	{
		sequence->skip();
	}
	SECTION("as a source is hidden")
	{
		REQUIRE(sequence->setShown("a", false));
	}
	SECTION("as the next is skipped before it shows")
	{
		sequence->skip();
		REQUIRE_FALSE(passes->afterClip(first, 1).empty());
		sequence->skip();
		REQUIRE(sequence->state().source() == "c");
		next = '3';
	}
	const std::string waiting = passes->afterClip(first, 3);
	CHECK(waiting == std::string(std::max<size_t>(waiting.size(), 3), '1'));
	CHECK_FALSE(sequence->player()->state().drawn);
	gate.open();
	REQUIRE(passes->untilDrawn(next));

	while (sequence->state().phase() == AirPhase::Source) {
		sequence->skip();
	}
	REQUIRE(sequence->state().phase() == AirPhase::Outro);
	REQUIRE(passes->untilDrawn('i'));
	REQUIRE(runUntil([&] { return !sequence->air().onAir(); }));
	REQUIRE(passes->untilDrawn('-'));
	const std::string drawn = passes->drawn();
	CAPTURE(drawn);
	CHECK_FALSE(hasGap(drawn));

	passes.reset();
	sequence.reset();
	obs_wait_for_destroy_queue();
}

TEST_CASE_METHOD(ObsFixture, "an intro gives way to the first picture of the replay on the same pass",
		 "[obs][sequence][air]")
{
	DecodeGate gate;
	registerReplaySource([&gate](bool) { return std::make_unique<ColorDecoder>(gate); });
	registerFade();
	const UiTasks ui;
	const TempDirectory folder;
	ReplayLibrary library;
	const Captured captured(library, {"a", "b", "c"}, 120, kColorApart);
	std::optional<Captured> newer;
	ReplayStore store;
	std::optional<SequencePlayer> sequence(std::in_place, library, store);
	REQUIRE(sequence->player());
	AirSettings air;
	air.intro = {AirMediaKind::Image, fileIn(folder, "intro.png"), 60000ms};
	setAir(*sequence, air);
	setSize(sequence->air().partSource(AirPhase::Intro));

	int64_t first = 0;
	int given = 0;
	bool hidden = false;
	SECTION("with nothing cued") {}
	SECTION("with another replay cued")
	{
		newer.emplace(library, std::vector<std::string>{"z"}, 2);
		sequence->cueCurrent();
		REQUIRE(sequence->cuedReplay() == newer->id());
		// Its frames are numbered as those of the first source.
		given = 1;
		REQUIRE(gate.untilGiven(first, given));
		// It is looked at slower, which is not for the one that goes on air.
		sequence->player()->setRate(500);
	}
	SECTION("with another source first once the intro plays")
	{
		hidden = true;
	}
	SECTION("with the replay cued, and another source first once the intro plays")
	{
		sequence->cueCurrent();
		REQUIRE(sequence->cuedReplay() == captured.id());
		hidden = true;
	}
	// Where only a picture that fills the canvas is.
	std::optional<PassWatch> passes(std::in_place, *sequence, 200);

	REQUIRE(sequence->putOnAir(captured.id()));
	CHECK(sequence->player()->rateAhead() == 1000);
	REQUIRE(passes->untilDrawn('i'));
	if (hidden) {
		REQUIRE(sequence->setShown("a", false));
		first = 1;
	}
	REQUIRE(sequence->state().phase() == AirPhase::Intro);
	// Nobody draws the replay source yet. A second picture asked for says that the player
	// is done with the first.
	REQUIRE(gate.untilGiven(first, given + 1));
	const PlayerState waiting = sequence->player()->state();
	CHECK(waiting.frame == 0);
	CHECK_FALSE(waiting.playing);
	sequence->player()->step(1);
	REQUIRE(gate.untilGiven(first, given + 2));
	const uint64_t clip = sequence->player()->state().clip;

	gate.close(0);
	// The player sees at a tick what waits to be drawn. Ended between two passes, the intro
	// leaves the transition a tick to place the replay before it draws it.
	waitForPasses(1);
	{
		const TicksHeld held;
		sequence->skip();
	}
	REQUIRE(sequence->state().phase() == AirPhase::Source);
	CHECK(passes->untilDrawn(static_cast<char>('1' + first)));
	CHECK(sequence->player()->state().clip == clip);
	CHECK(playerUntil(*sequence, [](const PlayerState &state) { return state.playing; }));
	const std::string drawn = passes->drawn();
	CAPTURE(drawn);
	CHECK_FALSE(hasGap(drawn));
	gate.open();

	passes.reset();
	sequence.reset();
	obs_wait_for_destroy_queue();
}

TEST_CASE_METHOD(ObsFixture, "a part that plays out reaches the UI thread once, after a pass is drawn",
		 "[obs][sequence][air]")
{
	registerReplaySource({});
	registerFade();
	const UiTasks ui;
	const TempDirectory folder;
	ReplayLibrary library;
	// A clip of a sixth of a second.
	const Captured captured(library, {"a"}, 2);
	std::optional<TasksMidPass> early(std::in_place);
	ReplayStore store;
	std::optional<SequencePlayer> sequence(std::in_place, library, store);
	REQUIRE(sequence->player());
	AirSettings air;
	air.intro = {AirMediaKind::Image, fileIn(folder, "intro.png"), 100ms};
	air.outro = {AirMediaKind::Image, fileIn(folder, "outro.png"), 100ms};
	air.back.duration = 100ms;
	setAir(*sequence, air);
	// The looks for both files are told at a tick, as nothing on air waits for them.
	waitForPasses(2);
	size_t looks = 0;
	{
		const TicksHeld held;
		UiTasks::run();
		looks = early->value();
	}

	REQUIRE(sequence->putOnAir(captured.id()));
	REQUIRE(sequence->state().phase() == AirPhase::Intro);
	for (const AirPhase next : {AirPhase::Source, AirPhase::Outro, AirPhase::Live}) {
		REQUIRE(waitFor([] { return UiTasks::pending() > 0; }, 10s));
		// The pass that had it queued is over.
		const TicksHeld held;
		CHECK(UiTasks::run() == 1);
		CHECK(sequence->state().phase() == next);
	}
	CHECK(sequence->air().leaving());
	REQUIRE(waitFor([] { return UiTasks::pending() > 0; }, 10s));
	{
		const TicksHeld held;
		CHECK(UiTasks::run() == 1);
	}
	CHECK_FALSE(sequence->air().onAir());
	waitForPasses(2);
	CHECK(UiTasks::pending() == 0);
	CHECK(early->value() == looks);

	sequence.reset();
	early.reset();
	obs_wait_for_destroy_queue();
}

TEST_CASE_METHOD(ObsFixture, "a replay put on air shows nothing of what was cued before", "[obs][sequence][air]")
{
	DecodeGate gate;
	registerReplaySource([&gate](bool) { return std::make_unique<ColorDecoder>(gate); });
	const UiTasks ui;
	ReplayLibrary library;
	const Captured older(library, {"a", "b"}, 120, kColorApart);
	const Captured newer(library, {"a", "b", "c"}, 120, kColorApart);
	ReplayStore store;
	std::optional<SequencePlayer> sequence(std::in_place, library, store);
	REQUIRE(sequence->player());
	std::optional<PassWatch> passes(std::in_place, *sequence);
	sequence->setEntries({{"c", true}, {"a", true}, {"b", true}});
	sequence->cueCurrent();
	REQUIRE(sequence->cuedSource() == "c");
	REQUIRE(runUntil([&] {
		drawOffAir(sequence->source());
		return sequence->player()->state().drawn.has_value();
	}));
	const uint64_t before = sequence->player()->state().clip;

	// Nothing is decoded of the first source while it is on air, nor of the one after it.
	gate.close(0);
	SECTION("the replay cued, on another source by then")
	{
		REQUIRE(sequence->setShown("c", false));
		REQUIRE(sequence->cuedSource() == "a");
		const TicksHeld held;
		REQUIRE(sequence->putOnAir(newer.id()));
	}
	SECTION("another replay")
	{
		const TicksHeld held;
		REQUIRE(sequence->putOnAir(older.id()));
	}
	CHECK(playing(*sequence) == "a");
	const std::string started = passes->afterClip(before, 3);
	CHECK(started == std::string(std::max<size_t>(started.size(), 3), '-'));
	const uint64_t first = sequence->player()->state().clip;
	sequence->skip();
	REQUIRE(playing(*sequence) == "b");
	const std::string waiting = passes->afterClip(first, 3);
	CHECK(waiting == std::string(std::max<size_t>(waiting.size(), 3), '-'));
	gate.open();
	CHECK(passes->untilDrawn('2'));

	passes.reset();
	sequence.reset();
	obs_wait_for_destroy_queue();
}

TEST_CASE_METHOD(ObsFixture, "a sequence goes back to live when cut short, and not before", "[obs][sequence]")
{
	registerReplaySource({});
	const UiTasks ui;
	ReplayLibrary library;
	ReplayStore store;
	std::optional<SequencePlayer> sequence(std::in_place, library, store);
	REQUIRE(sequence->player());

	const Captured captured(library, {"a", "b"}, 120);
	REQUIRE(sequence->putOnAir(captured.id()));
	CHECK(playing(*sequence) == "a");
	// One replay at a time.
	CHECK_FALSE(sequence->putOnAir(captured.id()));

	// Someone who takes the clip off its end as it gets there keeps it on air.
	sequence->player()->seek(captured.lastFrame() - 50ms);
	REQUIRE(playerUntil(*sequence, [](const PlayerState &state) { return state.ended; }));
	sequence->player()->step(-1);
	REQUIRE(playerUntil(*sequence, [](const PlayerState &state) { return !state.ended; }));
	REQUIRE(waitFor([] { return UiTasks::pending() > 0; }, 10s));
	UiTasks::run();
	CHECK(sequence->state().phase() == AirPhase::Source);
	CHECK(sequence->state().source() == "a");

	// Played to the end again, it moves on.
	sequence->player()->play();
	REQUIRE(runUntil([&] { return sequence->state().source() == "b"; }));
	CHECK(playing(*sequence) == "b");
	const uint64_t onAir = sequence->player()->state().clip;

	sequence->takeOffAir();
	CHECK(sequence->state().phase() == AirPhase::Live);
	CHECK(cuedOn(*sequence, captured.id(), "a", onAir));
	sequence->skip();
	CHECK(sequence->state().phase() == AirPhase::Live);

	sequence.reset();
	obs_wait_for_destroy_queue();
}

TEST_CASE_METHOD(ObsFixture, "a sequence back to live lets go of the replay", "[obs][sequence]")
{
	registerReplaySource({});
	const UiTasks ui;
	ReplayLibrary library;
	ReplayStore store;
	std::optional<SequencePlayer> sequence(std::in_place, library, store);
	REQUIRE(sequence->player());

	const Captured captured(library, {"a"}, 120);
	REQUIRE(sequence->putOnAir(captured.id()));
	const std::weak_ptr<const tapeloop::ReplayIndex> index = library.find(captured.id())->index;
	// Gone from the library, the replay stays with the sequence while it is on air.
	REQUIRE(library.remove(captured.id()));
	CHECK_FALSE(index.expired());
	sequence->takeOffAir();
	CHECK(index.expired());

	sequence.reset();
	obs_wait_for_destroy_queue();
}

TEST_CASE_METHOD(ObsFixture, "a sequence leaves out what has nothing to play", "[obs][sequence]")
{
	registerReplaySource({});
	const UiTasks ui;
	ReplayLibrary library;
	ReplayStore store;
	std::optional<SequencePlayer> sequence(std::in_place, library, store);
	REQUIRE(sequence->player());

	const Captured captured(library, {"a", "b"}, 2);
	sequence->setEntries({{"a", false}, {"b", false}});
	CHECK_FALSE(sequence->putOnAir(captured.id()));
	CHECK(sequence->state().phase() == AirPhase::Live);

	REQUIRE(sequence->setShown("a", true));
	CHECK_FALSE(sequence->putOnAir(0));

	// Found on disk, with a manifest that cannot be read.
	const uint64_t unreadable = addFound(library, "missing.tlr");
	CHECK_FALSE(sequence->putOnAir(unreadable));
	REQUIRE(library.pick(unreadable));
	sequence->cueCurrent();
	REQUIRE(waitFor([&] { return store.readsDone() == 1; }, 10s));
	CHECK(holdsFor(50ms, [&] { return sequence->cuedReplay() == 0; }));
	CHECK_FALSE(sequence->putOnAir(unreadable));

	// Damaged, even if what it names can be read.
	const TempDirectory folder;
	tapeloop::FoundReplay found;
	found.broadcast = "Broadcast";
	found.id = tapeloop::newReplayId();
	found.sources = {{"a", "Camera a"}};
	found.manifest =
		tapeloop::ReplayWriter().write(captureOf(folder.path(), {sourceOf("a", makeGops(2))})).manifest;
	found.intact = false;
	const uint64_t damaged = library.addFound(found);
	REQUIRE(damaged != 0);
	CHECK_FALSE(sequence->putOnAir(damaged));
	CHECK(sequence->state().phase() == AirPhase::Live);

	sequence.reset();
	obs_wait_for_destroy_queue();
}

TEST_CASE_METHOD(ObsFixture, "a replay that did not go on air says why until the next try", "[obs][sequence][air]")
{
	AirSetup setup;
	const auto refusalOf = [&](uint64_t id) {
		CHECK_FALSE(setup.sequence->putOnAir(id));
		return setup.sequence->airRefusal();
	};
	CHECK(setup.sequence->airRefusal() == AirRefusal::None);

	const OBSSourceAutoRelease other =
		obs_source_create_private(tapeloop::test::kTestPatternId, "Another plugin", nullptr);
	obs_set_output_source(kAirChannel, other);
	CHECK(refusalOf(setup.captured.id()) == AirRefusal::ChannelBusy);
	obs_set_output_source(kAirChannel, nullptr);

	// Not the current replay, it has nothing in memory to play and is not read.
	const uint64_t unreadable = addFound(setup.library, "missing.tlr");
	CHECK(refusalOf(unreadable) == AirRefusal::Unreadable);
	REQUIRE(setup.library.pick(unreadable));
	{
		const tapeloop::test::LogCounter logged("cannot be read, so it cannot go on air");
		CHECK(refusalOf(unreadable) == AirRefusal::NotReady);
		CHECK(runUntil([&] { return setup.sequence->airRefusal() == AirRefusal::Unreadable; }));
		CHECK(logged.lines == 1);
		// Asked again, it is read again, and says what it was last time meanwhile.
		CHECK(refusalOf(unreadable) == AirRefusal::Unreadable);
		CHECK(runUntil([&] { return logged.lines == 2; }));
		CHECK(setup.sequence->airRefusal() == AirRefusal::Unreadable);
	}
	setup.library.unpick();

	tapeloop::FoundReplay found;
	found.broadcast = "Broadcast";
	found.id = tapeloop::newReplayId();
	found.sources = {{"a", "Camera a"}};
	found.manifest =
		tapeloop::ReplayWriter().write(captureOf(setup.folder.path(), {sourceOf("a", makeGops(2))})).manifest;
	found.intact = false;
	const uint64_t damaged = setup.library.addFound(found);
	REQUIRE(damaged != 0);
	{
		const tapeloop::test::LogCounter logged("is damaged, so it cannot go on air");
		CHECK(refusalOf(damaged) == AirRefusal::Damaged);
		CHECK(logged.lines == 1);
	}

	// Neither a replay with every source hidden nor one with a single frame has anything to
	// play.
	{
		const tapeloop::test::LogCounter logged("has anything to play");
		setup.sequence->setEntries({{"a", false}});
		CHECK(refusalOf(setup.captured.id()) == AirRefusal::CannotPlay);
		REQUIRE(setup.sequence->setShown("a", true));
		// Shown again, it can go on air, and the reason stands until the next try.
		CHECK(setup.sequence->airRefusal() == AirRefusal::CannotPlay);
		CHECK(logged.lines == 1);

		const Gops gops = makeGops(1);
		const Nanoseconds first = gops.front()->startTime();
		const uint64_t still = setup.library.addCaptured(
			captureOf("unused", {{"a", "Camera a", tapeloop::Clip(gops, first, first)}}), "Broadcast");
		REQUIRE(still != 0);
		CHECK(refusalOf(still) == AirRefusal::CannotPlay);
		CHECK(logged.lines == 2);
	}

	// No replay at all is not a refusal to explain.
	CHECK(refusalOf(0) == AirRefusal::None);

	// A collection going away leaves nothing to say, and nothing goes on air until opened.
	setup.sequence->setEntries({{"a", false}});
	CHECK(refusalOf(setup.captured.id()) == AirRefusal::CannotPlay);
	setup.sequence->close();
	CHECK(setup.sequence->airRefusal() == AirRefusal::None);
	CHECK(refusalOf(damaged) == AirRefusal::None);
	setup.sequence->open();

	CHECK(refusalOf(damaged) == AirRefusal::Damaged);
	setup.sequence->setEntries({{"a", false}});
	CHECK(refusalOf(setup.captured.id()) == AirRefusal::CannotPlay);
	REQUIRE(setup.sequence->setShown("a", true));
	setup.putOnAir();
	CHECK(setup.sequence->airRefusal() == AirRefusal::None);
}

TEST_CASE_METHOD(ObsFixture, "a press with a replay on air says so and leaves it alone", "[obs][sequence][air]")
{
	AirSetup setup;
	setup.putOnAir();
	REQUIRE(playerUntil(*setup.sequence, [](const PlayerState &state) { return state.loaded && state.playing; }));
	const uint64_t clip = setup.sequence->player()->state().clip;
	const tapeloop::test::LogCounter logged("A replay is already on air");
	// Whatever the press names.
	for (const uint64_t id : {setup.captured.id(), uint64_t{0}}) {
		CAPTURE(id);
		CHECK_FALSE(setup.sequence->putOnAir(id));
		CHECK(setup.sequence->airRefusal() == AirRefusal::AlreadyOnAir);
		CHECK(setup.sequence->replayPlaying() == setup.captured.id());
	}
	CHECK(logged.lines == 2);
	CHECK(setup.phase() == AirPhase::Source);
	CHECK(setup.sequence->player()->state().clip == clip);
	CHECK(setup.sequence->player()->state().playing);

	// Gone with the replay, and not back with the next one.
	setup.sequence->takeOffAir();
	REQUIRE(setup.phase() == AirPhase::Live);
	CHECK(setup.sequence->airRefusal() == AirRefusal::None);
	setup.putOnAir();
	CHECK(setup.sequence->airRefusal() == AirRefusal::None);

	// The same when it ends by itself rather than by a press.
	CHECK_FALSE(setup.sequence->putOnAir(setup.captured.id()));
	CHECK(setup.sequence->airRefusal() == AirRefusal::AlreadyOnAir);
	setup.sequence->programWentBlack();
	REQUIRE(setup.phase() == AirPhase::Live);
	CHECK(setup.sequence->airRefusal() == AirRefusal::None);
}

TEST_CASE_METHOD(ObsFixture, "a refused press leaves the cued replay as the one that plays", "[obs][sequence][air]")
{
	AirSetup setup;
	const Captured newer(setup.library, {"a"}, 120);
	setup.sequence->cueCurrent();
	REQUIRE(setup.sequence->cuedReplay() == newer.id());
	const OBSSourceAutoRelease other =
		obs_source_create_private(tapeloop::test::kTestPatternId, "Another plugin", nullptr);
	obs_set_output_source(kAirChannel, other);
	CHECK_FALSE(setup.sequence->putOnAir(setup.captured.id()));
	CHECK(setup.sequence->airRefusal() == AirRefusal::ChannelBusy);
	CHECK(setup.sequence->replayPlaying() == newer.id());
	obs_set_output_source(kAirChannel, nullptr);
	setup.putOnAir();
	CHECK(setup.sequence->replayPlaying() == setup.captured.id());
}

TEST_CASE_METHOD(ObsFixture, "a replay without a player to go on air through says so", "[obs][sequence][air]")
{
	// The replay source is not registered, so libobs cannot make it.
	const UiTasks ui;
	ReplayLibrary library;
	ReplayStore store;
	std::optional<SequencePlayer> sequence(std::in_place, library, store);
	REQUIRE_FALSE(sequence->player());
	const Captured captured(library, {"a"}, 2);

	const tapeloop::test::LogCounter logged("replay player could not be made");
	CHECK_FALSE(sequence->putOnAir(captured.id()));
	CHECK(sequence->airRefusal() == AirRefusal::CannotPlay);
	CHECK(logged.lines == 1);
	CHECK_FALSE(sequence->putOnAir(0));
	CHECK(sequence->airRefusal() == AirRefusal::None);

	sequence.reset();
	obs_wait_for_destroy_queue();
}

#ifndef _WIN32
TEST_CASE_METHOD(ObsFixture, "a replay whose manifest is a named pipe is refused without waiting for a writer",
		 "[obs][sequence][air]")
{
	AirSetup setup;
	const std::filesystem::path pipe = setup.folder.path() / "pipe.tplp";
	// The watchdog lets a read that waits for a writer go, so that it fails the test
	// instead of hanging it.
	const tapeloop::test::FifoWatchdog watchdog(pipe);
	const uint64_t id = addFound(setup.library, pipe);
	REQUIRE(setup.library.pick(id));
	CHECK_FALSE(setup.sequence->putOnAir(id));
	CHECK(runUntil([&] { return setup.sequence->airRefusal() == AirRefusal::Unreadable; }));
	CHECK_FALSE(watchdog.released());
}

#endif

TEST_CASE_METHOD(ObsFixture, "a replay still being read neither holds the UI thread nor goes on air by itself",
		 "[obs][sequence][air]")
{
	SlowSetup setup;
	const tapeloop::test::LogCounter logged("is still being read, so it does not go on air");
	REQUIRE(setup.library.pick(setup.found));
	setup.sequence->cueCurrent();
	// Reading the manifest here would wait until HeldRead gives up, and go on air.
	CHECK_FALSE(setup.sequence->putOnAir(setup.found));
	CHECK(setup.sequence->airRefusal() == AirRefusal::NotReady);
	CHECK(setup.store.readsDone() == 0);
	CHECK(setup.sequence->cuedReplay() == 0);
	CHECK(logged.lines == 1);

	REQUIRE(HeldRead::waitAsked());
	HeldRead::letGo();
	CHECK(runUntil([&] { return setup.sequence->airRefusal() == AirRefusal::None; }));
	CHECK(cuedOn(*setup.sequence, setup.found, "a"));
	CHECK(holdsFor(200ms, [&] { return channelName().empty() && !setup.sequence->air().onAir(); }));
	CHECK(setup.store.readsDone() == 1);

	REQUIRE(setup.sequence->putOnAir(setup.found));
	CHECK(setup.sequence->airRefusal() == AirRefusal::None);
	CHECK(playing(*setup.sequence) == "a");
	CHECK_FALSE(channelName().empty());
	CHECK(setup.store.readsDone() == 1);
}

TEST_CASE_METHOD(ObsFixture, "a read that ends too late for its replay is dropped", "[obs][sequence][air]")
{
	SlowSetup setup;
	setup.pickFound();
	CHECK_FALSE(setup.sequence->putOnAir(setup.found));
	REQUIRE(setup.sequence->airRefusal() == AirRefusal::NotReady);

	uint64_t cued = 0;
	SECTION("another replay is the current one")
	{
		setup.library.unpick();
		setup.sequence->cueCurrent();
		cued = setup.captured.id();
	}
	SECTION("the replay was deleted")
	{
		REQUIRE(setup.library.remove(setup.found));
		setup.sequence->cueCurrent();
		cued = setup.captured.id();
	}
	SECTION("the library was emptied for another broadcast folder")
	{
		setup.library.clear();
		setup.sequence->cueCurrent();
	}
	SECTION("the sequence was closed")
	{
		setup.sequence->close();
	}
	SECTION("the sequence is gone")
	{
		setup.sequence.reset();
	}
	const auto asExpected = [&] {
		return !setup.sequence || (setup.sequence->airRefusal() == AirRefusal::None &&
					   setup.sequence->cuedReplay() == cued && !setup.sequence->air().onAir());
	};
	CHECK(asExpected());

	HeldRead::letGo();
	// The store reads indexes in order, so once this one is done so is the one dropped.
	const auto after = setup.store.readIndex(setup.manifest);
	REQUIRE(runUntil([&] { return after->done(); }));
	CHECK(after->index());
	CHECK(holdsFor(100ms, asExpected));
	CHECK(channelName().empty());
}

TEST_CASE_METHOD(ObsFixture, "a read that ends too late leaves the next replay from disk to its own",
		 "[obs][sequence][air]")
{
	SlowSetup setup;
	setup.pickFound();
	CHECK_FALSE(setup.sequence->putOnAir(setup.found));
	REQUIRE(setup.sequence->airRefusal() == AirRefusal::NotReady);

	const std::filesystem::path manifest =
		tapeloop::ReplayWriter()
			.write(captureOf(setup.folder.path() / "next", {sourceOf("b", makeGops(120))}))
			.manifest;
	const uint64_t next = addFound(setup.library, manifest, {"b"});
	REQUIRE(setup.library.pick(next));
	setup.sequence->cueCurrent();
	// The press refused was for the other replay.
	CHECK(setup.sequence->airRefusal() == AirRefusal::None);
	CHECK(setup.sequence->cuedReplay() == 0);
	CHECK_FALSE(setup.sequence->putOnAir(next));
	CHECK(setup.sequence->airRefusal() == AirRefusal::NotReady);

	HeldRead::letGo();
	CHECK(cuedOn(*setup.sequence, next, "b"));
	CHECK(setup.store.readsDone() == 2);
	CHECK(setup.sequence->airRefusal() == AirRefusal::None);
	REQUIRE(setup.sequence->putOnAir(next));
	CHECK(playing(*setup.sequence) == "b");
}

TEST_CASE_METHOD(ObsFixture, "a replay captured goes on air while another one is read", "[obs][sequence][air]")
{
	SlowSetup setup;
	setup.pickFound();
	setup.library.unpick();
	setup.sequence->cueCurrent();
	REQUIRE(setup.sequence->putOnAir(setup.captured.id()));
	CHECK(playing(*setup.sequence) == "a");
	CHECK(setup.store.readsDone() == 0);

	// What the store read for the replay picked meanwhile waits for the one on air.
	REQUIRE(setup.library.pick(setup.found));
	setup.sequence->cueCurrent();
	const uint64_t token = setup.sequence->state().token();
	HeldRead::letGo();
	REQUIRE(runUntil([&] { return setup.store.readsDone() == 2; }));
	CHECK(holdsFor(100ms,
		       [&] { return setup.sequence->state().token() == token && setup.sequence->cuedReplay() == 0; }));
	setup.sequence->takeOffAir();
	CHECK(cuedOn(*setup.sequence, setup.found, "a"));
	CHECK(setup.sequence->putOnAir(setup.found));
	CHECK(setup.store.readsDone() == 2);
}

TEST_CASE_METHOD(ObsFixture, "closing with a read under way leaves the read to the store", "[obs][sequence][air]")
{
	registerReplaySource({});
	const UiTasks ui;
	const TempDirectory folder;
	ReplayLibrary library;
	const uint64_t found = addFound(
		library,
		tapeloop::ReplayWriter().write(captureOf(folder.path(), {sourceOf("a", makeGops(2))})).manifest);
	std::optional<ReplayStore> store(std::in_place);
	std::optional<SequencePlayer> sequence(std::in_place, library, *store);
	const HeldRead slow(library.find(found)->manifest);
	sequence->cueCurrent();
	REQUIRE(HeldRead::waitAsked());

	// In the order the plugin goes in. Only the store waits for the read under way.
	sequence.reset();
	CHECK(store->readsDone() == 0);
	HeldRead::letGo();
	store.reset();
	UiTasks::run();
	obs_wait_for_destroy_queue();
}

TEST_CASE_METHOD(ObsFixture, "a read that ends during an intro leaves the source that waits for its end alone",
		 "[obs][sequence][air]")
{
	ColorSetup setup;
	SequencePlayer &sequence = *setup.sequence;
	AirSettings air;
	air.intro = {AirMediaKind::Image, fileIn(setup.folder, "intro.png"), 60000ms};
	setAir(sequence, air);
	setSize(sequence.air().partSource(AirPhase::Intro));
	const Captured captured(setup.library, {"a", "b", "c"}, 120, kColorApart);
	setup.pickFound();

	uint64_t onAir = captured.id();
	int64_t first = 0;
	bool readable = true;
	SECTION("of the replay itself, which went on air before the UI thread was told")
	{
		onAir = setup.found;
		HeldRead::letGo();
		REQUIRE(waitFor([] { return UiTasks::pending() > 0; }, 10s));
	}
	SECTION("of another replay") {}
	SECTION("of another replay, with another source first by then")
	{
		first = 1;
	}
	SECTION("of another replay, which cannot be read")
	{
		readable = false;
		REQUIRE(std::filesystem::remove(setup.manifest));
	}
	std::optional<PassWatch> passes(std::in_place, sequence, 200);
	REQUIRE(sequence.putOnAir(onAir));
	REQUIRE(passes->untilDrawn('i'));
	if (first != 0) {
		REQUIRE(sequence.setShown("a", false));
	}
	REQUIRE(setup.gate.untilGiven(first, 1));
	const uint64_t clip = setup.clip();

	if (onAir == setup.found) {
		REQUIRE(UiTasks::run() > 0);
	} else {
		setup.endRead();
	}
	CHECK(sequence.state().phase() == AirPhase::Intro);
	CHECK(sequence.cuedReplay() == 0);
	CHECK(setup.clip() == clip);
	REQUIRE(sequence.setShown("c", false));
	CHECK(setup.clip() == clip);

	// A second picture asked for says that the player is done with the first.
	sequence.player()->step(1);
	REQUIRE(setup.gate.untilGiven(first, 2));
	setup.gate.close(0);
	waitForPasses(1);
	{
		const TicksHeld held;
		sequence.skip();
	}
	REQUIRE(sequence.state().phase() == AirPhase::Source);
	CHECK(passes->untilDrawn(static_cast<char>('1' + first)));
	CHECK(sequence.player()->state().clip == clip);
	const std::string drawn = passes->drawn();
	CAPTURE(drawn);
	CHECK_FALSE(hasGap(drawn));
	setup.gate.open();

	// What was read is there once the replay is over.
	sequence.takeOffAir();
	REQUIRE(runUntil([&] { return !sequence.air().onAir(); }));
	if (readable) {
		CHECK(cuedOn(sequence, setup.found, first == 0 ? "a" : "b", clip));
	} else {
		CHECK(sequence.cuedReplay() == 0);
	}
	passes.reset();
}

TEST_CASE_METHOD(ObsFixture, "a source still being read from disk as the intro ends shows once it is read",
		 "[obs][sequence][air]")
{
	ColorSetup setup;
	SequencePlayer &sequence = *setup.sequence;
	AirSettings air;
	air.intro = {AirMediaKind::Image, fileIn(setup.folder, "intro.png"), 60000ms};
	setAir(sequence, air);
	setSize(sequence.air().partSource(AirPhase::Intro));
	HeldRead::letGo();
	REQUIRE(setup.library.pick(setup.found));
	sequence.cueCurrent();
	REQUIRE(cuedOn(sequence, setup.found, "a"));
	const uint64_t cued = setup.clip();
	const std::optional<tapeloop::ReplayIndex> index = tapeloop::readReplayIndex(setup.manifest);
	REQUIRE(index);
	const tapeloop::StoredSource &first = index->sources[1];
	REQUIRE(first.key == "b");

	std::optional<PassWatch> passes(std::in_place, sequence, 200);
	REQUIRE(sequence.putOnAir(setup.found));
	REQUIRE(passes->untilDrawn('i'));
	HeldRead::holdInstead(tapeloop::segmentPath(setup.manifest, first, first.gops.front().segment));
	REQUIRE(sequence.setShown("a", false));
	REQUIRE(HeldRead::waitAsked());
	const uint64_t clip = setup.clip();
	CHECK(clip == cued + 1);

	sequence.skip();
	REQUIRE(playing(sequence) == "b");
	REQUIRE(passes->untilDrawn('-'));
	const std::string waiting = passes->afterClip(cued, 3);
	CHECK(waiting == std::string(std::max<size_t>(waiting.size(), 3), '-'));
	HeldRead::letGo();
	CHECK(passes->untilDrawn('2'));
	CHECK(sequence.player()->state().clip == clip);
	const std::string drawn = passes->drawn();
	CAPTURE(drawn);
	CHECK(drawn.find('1') == std::string::npos);
	passes.reset();
}

TEST_CASE_METHOD(ObsFixture, "the last picture of a source stays while the next one is read from disk",
		 "[obs][sequence][air]")
{
	ColorSetup setup;
	SequencePlayer &sequence = *setup.sequence;
	const std::filesystem::path other =
		tapeloop::ReplayWriter()
			.write(captureOf(setup.folder.path() / "other", {sourceOf("a", makeGops(120))}))
			.manifest;
	HeldRead::letGo();
	REQUIRE(setup.library.pick(setup.found));
	sequence.cueCurrent();
	REQUIRE(cuedOn(sequence, setup.found, "a"));
	const std::optional<tapeloop::ReplayIndex> index = tapeloop::readReplayIndex(setup.manifest);
	REQUIRE(index);
	const tapeloop::StoredSource &next = index->sources[1];
	REQUIRE(next.key == "b");

	std::optional<PassWatch> passes(std::in_place, sequence);
	REQUIRE(sequence.putOnAir(setup.found));
	REQUIRE(passes->untilDrawn('1'));
	const uint64_t first = setup.clip();
	HeldRead::holdInstead(tapeloop::segmentPath(setup.manifest, next, next.gops.front().segment));
	sequence.player()->seek(index->sources[0].out - 50ms);
	REQUIRE(runUntil([&] { return sequence.state().source() == "b"; }));
	REQUIRE(HeldRead::waitAsked());
	const std::string waiting = passes->afterClip(first, 3);
	CHECK(waiting == std::string(std::max<size_t>(waiting.size(), 3), '1'));
	CHECK_FALSE(sequence.player()->state().drawn);
	const uint64_t second = setup.clip();

	SECTION("until it has one to show, whatever else is read meanwhile")
	{
		const uint64_t before = setup.store.readsDone();
		const uint64_t picked = addFound(setup.library, other);
		REQUIRE(setup.library.pick(picked));
		sequence.cueCurrent();
		REQUIRE(waitFor([&] { return setup.store.readsDone() > before; }, 10s));
		waitForPasses(2);
		REQUIRE(UiTasks::run() > 0);
		CHECK(setup.clip() == second);
		CHECK(passes->drawn().back() == '1');
		HeldRead::letGo();
		CHECK(passes->untilDrawn('2'));
		CHECK(sequence.player()->state().clip == second);
		const std::string drawn = passes->drawn();
		CAPTURE(drawn);
		CHECK_FALSE(hasGap(drawn));
	}
	SECTION("and not after the replay, which the next one on air does not show either")
	{
		sequence.takeOffAir();
		REQUIRE(runUntil([&] { return !sequence.air().onAir(); }));
		REQUIRE(passes->untilDrawn('-'));
		const Captured captured(setup.library, {"a"}, 120);
		const uint64_t cued = setup.clip();
		REQUIRE(sequence.putOnAir(captured.id()));
		const std::string started = passes->afterClip(cued, 3);
		CHECK(started == std::string(std::max<size_t>(started.size(), 3), '-'));
		HeldRead::letGo();
		CHECK(passes->untilDrawn('1'));
	}
	passes.reset();
}

TEST_CASE_METHOD(ObsFixture, "a read that ends during the way back waits for its end", "[obs][sequence][air]")
{
	ColorSetup setup;
	SequencePlayer &sequence = *setup.sequence;
	AirSettings air;
	air.back.duration = 60000ms;
	setAir(sequence, air);
	const Captured captured(setup.library, {"a"}, 120);
	setup.pickFound();
	REQUIRE(sequence.putOnAir(captured.id()));
	REQUIRE(playing(sequence) == "a");
	sequence.takeOffAir();
	REQUIRE(sequence.air().leaving());
	const uint64_t clip = setup.clip();

	setup.endRead();
	CHECK(sequence.air().leaving());
	CHECK(sequence.cuedReplay() == 0);
	CHECK(setup.clip() == clip);

	sequence.programWentBlack();
	CHECK(cuedOn(sequence, setup.found, "a", clip));
}

TEST_CASE_METHOD(ObsFixture, "a replay goes on air without an intro still being looked for", "[obs][sequence][air]")
{
	SlowSetup setup;
	const TempDirectory media;
	setup.pickFound();
	setup.library.unpick();
	setup.sequence->cueCurrent();

	// The look waits behind the read.
	AirSettings settings;
	settings.intro = {AirMediaKind::Image, fileIn(media, "intro.png"), 20000ms};
	setup.sequence->setAir(settings);
	CHECK_FALSE(setup.sequence->air().hasIntro());
	CHECK(setup.sequence->air().missingIntro().empty());
	const tapeloop::test::LogCounter logged("so the replay goes on air without");
	setup.putOnAir();
	CHECK(setup.phase() == AirPhase::Source);
	CHECK(logged.lines == 1);

	SECTION("found with the replay on air, it is there for the next one")
	{
		HeldRead::letGo();
		REQUIRE(runUntil([&] { return setup.store.readsDone() == 2; }));
		CHECK(holdsFor(100ms,
			       [&] { return setup.phase() == AirPhase::Source && !setup.sequence->air().hasIntro(); }));
		setup.sequence->takeOffAir();
		CHECK(runUntil([&] { return setup.sequence->air().hasIntro(); }));
		setup.putOnAir();
		CHECK(setup.phase() == AirPhase::Intro);
	}
	SECTION("a look for a file that is not the intro any more is dropped")
	{
		setup.sequence->takeOffAir();
		settings.intro.path = (media.path() / "gone.png").string();
		setup.sequence->setAir(settings);
		HeldRead::letGo();
		CHECK(runUntil([&] { return setup.sequence->air().missingIntro() == settings.intro.path; }));
		CHECK_FALSE(setup.sequence->air().hasIntro());
	}
}

TEST_CASE_METHOD(ObsFixture, "a replay whose footage is gone from disk cannot be read", "[obs][sequence][air]")
{
	AirSetup setup;
	const std::filesystem::path manifest =
		tapeloop::ReplayWriter()
			.write(captureOf(setup.folder.path(),
					 {sourceOf("a", makeGops(120)), sourceOf("b", makeGops(120, 1000))}))
			.manifest;
	const uint64_t found = addFound(setup.library, manifest, {"a", "b"});
	// One file of one source is enough, as it is for the scan of the folder.
	std::vector<std::filesystem::path> segments;
	for (const auto &entry : std::filesystem::directory_iterator(manifest.parent_path() / "data")) {
		segments.push_back(entry.path());
	}
	REQUIRE(segments.size() >= 2);
	const std::filesystem::path moved = setup.folder.path() / "moved";
	std::filesystem::rename(segments.front(), moved);

	const tapeloop::test::LogCounter logged("cannot be read, so it cannot go on air");
	REQUIRE(setup.library.pick(found));
	CHECK_FALSE(setup.sequence->putOnAir(found));
	CHECK(setup.sequence->airRefusal() == AirRefusal::NotReady);
	CHECK(runUntil([&] { return setup.sequence->airRefusal() == AirRefusal::Unreadable; }));
	CHECK(setup.sequence->cuedReplay() == 0);
	CHECK(channelName().empty());
	CHECK(logged.lines == 1);

	// Each press reads it again, and says at once what is known of it.
	CHECK_FALSE(setup.sequence->putOnAir(found));
	CHECK(setup.sequence->airRefusal() == AirRefusal::Unreadable);
	CHECK(runUntil([&] { return logged.lines == 2; }));
	CHECK(setup.sequence->airRefusal() == AirRefusal::Unreadable);

	// Back in its place.
	std::filesystem::rename(moved, segments.front());
	CHECK_FALSE(setup.sequence->putOnAir(found));
	CHECK(setup.sequence->airRefusal() == AirRefusal::Unreadable);
	CHECK(cuedOn(*setup.sequence, found, "a"));
	CHECK(setup.sequence->airRefusal() == AirRefusal::None);
	CHECK(setup.sequence->putOnAir(found));
	CHECK(playing(*setup.sequence) == "a");
	CHECK(logged.lines == 2);
	CHECK(setup.store.readsDone() == 3);
}

TEST_CASE_METHOD(ObsFixture, "a replay saved this session goes on air with nothing to read first",
		 "[obs][sequence][air]")
{
	AirSetup setup;
	Gops gops = makeGops(120);
	std::optional<tapeloop::ReplayCapture> capture(captureOf(setup.folder.path(), {sourceOf("a", gops)}));
	const uint64_t id = setup.library.addCaptured(*capture, "Broadcast");
	setup.sequence->cueCurrent();
	REQUIRE(cuedOn(*setup.sequence, id, "a"));
	tapeloop::WrittenReplay written = tapeloop::ReplayWriter().write(*capture);
	REQUIRE(setup.library.stored(id, written.manifest, std::move(written.index)));
	// The buffers let go of the GOPs, so only its files are left.
	capture.reset();
	gops.clear();
	setup.library.releaseExpired();
	setup.sequence->cueCurrent();

	REQUIRE(setup.sequence->putOnAir(id));
	CHECK(playing(*setup.sequence) == "a");
	setup.sequence->takeOffAir();
	CHECK(cuedOn(*setup.sequence, id, "a"));
	CHECK(setup.sequence->putOnAir(id));
	CHECK(setup.store.readsDone() == 0);
}

TEST_CASE_METHOD(ObsFixture, "a replay saved a while ago goes on air while another one is being saved",
		 "[obs][sequence][air]")
{
	AirSetup setup;
	Gops gops = makeGops(120);
	std::optional<tapeloop::ReplayCapture> capture(captureOf(setup.folder.path(), {sourceOf("b", gops)}));
	const uint64_t id = setup.library.addCaptured(*capture, "Broadcast");
	tapeloop::WrittenReplay written = tapeloop::ReplayWriter().write(*capture);
	REQUIRE(setup.library.stored(id, written.manifest, std::move(written.index)));
	capture.reset();
	gops.clear();
	setup.library.releaseExpired();
	REQUIRE(setup.library.pick(setup.captured.id()));
	setup.sequence->cueCurrent();
	REQUIRE(cuedOn(*setup.sequence, setup.captured.id(), "a"));
	CHECK(setup.store.readsDone() == 0);

	const HeldWrites writes;
	setup.store.write(captureOf(setup.folder.path() / "next", {sourceOf("c", makeGops(2))}));
	REQUIRE(setup.library.pick(id));
	setup.sequence->cueCurrent();
	REQUIRE(cuedOn(*setup.sequence, id, "b"));
	CHECK(setup.store.readsDone() == 1);
	REQUIRE(setup.sequence->putOnAir(id));
	CHECK(playing(*setup.sequence) == "b");
	CHECK(setup.store.pending() == 1);
}

TEST_CASE_METHOD(ObsFixture, "a replay that finds the channel taken on its way on air says so and leaves it",
		 "[obs][sequence][air]")
{
	registerFade();
	AirSetup setup;
	Catalog catalog;
	setup.sequence->setTransitions(&catalog);
	AirSettings air;
	air.into = {"Swipe", 100ms};
	SECTION("going to the replay") {}
	SECTION("going to an intro")
	{
		air.intro = {AirMediaKind::Image, fileIn(setup.folder, "intro.png"), 20000ms};
	}
	setAir(*setup.sequence, air);

	const OBSSourceAutoRelease other =
		obs_source_create_private(tapeloop::test::kTestPatternId, "Another plugin", nullptr);
	catalog.takesChannel = other;
	CHECK_FALSE(setup.sequence->putOnAir(setup.captured.id()));
	catalog.takesChannel = nullptr;
	CHECK(setup.sequence->airRefusal() == AirRefusal::ChannelBusy);
	CHECK(setup.phase() == AirPhase::Live);
	CHECK_FALSE(setup.sequence->air().onAir());
	CHECK(channelName() == "Another plugin");
	// Cued again, off the channel.
	CHECK(cuedOn(*setup.sequence, setup.captured.id(), "a"));
	CHECK(channelName() == "Another plugin");

	obs_set_output_source(kAirChannel, nullptr);
	setup.putOnAir();
	CHECK(setup.sequence->airRefusal() == AirRefusal::None);
	CHECK(channelName() == "Tapeloop in");
}

TEST_CASE_METHOD(ObsFixture, "a replay out of memory on its way on air is on air or says it could not play",
		 "[obs][sequence][air]")
{
	if (!tapeloop::test::kAllocationFailures) {
		SKIP("allocations cannot be made to fail in this build");
	}
	registerFade();
	AirSetup setup;
	// As long as the UUID of a source, so that every copy of it allocates.
	const Captured replay(setup.library, {"5b1c7a52-3f0e-4a0b-9a53-0c4de2f1a7b8"}, 120);
	AirSettings air;
	std::optional<Captured> newer;
	bool cued = true;
	// Whether the press loads a clip, rather than the cue before it or the end of an intro.
	bool loads = true;
	SECTION("with another replay cued")
	{
		newer.emplace(setup.library, std::vector<std::string>{"z"}, 2);
	}
	SECTION("with the replay cued")
	{
		loads = false;
	}
	SECTION("with nothing cued")
	{
		cued = false;
	}
	SECTION("with nothing cued and an outro")
	{
		cued = false;
		air.outro = {AirMediaKind::Image, fileIn(setup.folder, "outro.png"), 20000ms};
	}
	SECTION("with nothing cued and an intro")
	{
		cued = false;
		loads = false;
		air.intro = {AirMediaKind::Image, fileIn(setup.folder, "intro.png"), 20000ms};
	}
	setAir(*setup.sequence, air);
	bool leftLive = false;
	for (size_t skip = 0;; ++skip) {
		CAPTURE(skip);
		// Every press starts from the same state, so that each of its allocations fails in
		// one of them, however many the standard library makes.
		setup.sequence->close();
		setup.sequence->open();
		if (cued) {
			setup.sequence->cueCurrent();
			REQUIRE(setup.sequence->cuedReplay() != 0);
		}
		bool threw = false;
		bool wentOnAir = false;
		bool triggered = false;
		{
			// Nothing of the test's own may allocate in here.
			const tapeloop::test::AllocationFailure failure(skip);
			try {
				wentOnAir = setup.sequence->putOnAir(replay.id());
			} catch (const std::bad_alloc &) {
				threw = true;
			}
			triggered = failure.triggered();
		}
		CAPTURE(threw);
		const bool live = setup.phase() == AirPhase::Live;
		CHECK(setup.phase() != AirPhase::Outro);
		CHECK(setup.sequence->airRefusal() == (live ? AirRefusal::CannotPlay : AirRefusal::None));
		CHECK(wentOnAir == !live);
		CHECK(setup.sequence->air().onAir() == !live);
		CHECK((live || setup.sequence->replayPlaying() == replay.id()));
		if (!threw && live) {
			leftLive = true;
		}
		if (live) {
			// Nothing of the failure is in the way of the next try.
			REQUIRE(setup.sequence->putOnAir(replay.id()));
			CHECK(setup.sequence->airRefusal() == AirRefusal::None);
		}
		if (!triggered) {
			break;
		}
	}
	// No clip could load in at least one of these, without an exception to tell it by.
	CHECK(leftLive == loads);
}

TEST_CASE_METHOD(ObsFixture, "a replay that cannot be loaded after its intro goes back to live without its outro",
		 "[obs][sequence][air]")
{
	if (!tapeloop::test::kAllocationFailures) {
		SKIP("allocations cannot be made to fail in this build");
	}
	AirSetup setup;
	AirSettings air;
	air.intro = {AirMediaKind::Image, fileIn(setup.folder, "intro.png"), 20000ms};
	air.outro = {AirMediaKind::Image, fileIn(setup.folder, "outro.png"), 20000ms};
	const Captured pair(setup.library, {"a", "b"}, 120);
	// Cued instead of the replay put on air, so that this one loads its clip during the intro.
	const Captured newer(setup.library, {"z"}, 2);
	setAir(*setup.sequence, air);
	const tapeloop::test::LogCounter logged("could be loaded");
	bool failed = false;
	for (size_t skip = 0;; ++skip) {
		CAPTURE(skip);
		REQUIRE(setup.sequence->putOnAir(pair.id()));
		REQUIRE(setup.phase() == AirPhase::Intro);
		// Loaded and never shown, so it does not bring the outro.
		CHECK(setup.sequence->playbackBytes() > 0);
		const int before = logged.lines;
		{
			const tapeloop::test::AllocationFailure failure;
			setup.sequence->setShown("a", false);
		}
		// Another try waits for the end of the intro.
		REQUIRE(setup.sequence->playbackBytes() == 0);
		CHECK(setup.phase() == AirPhase::Intro);
		CHECK(setup.sequence->airRefusal() == AirRefusal::None);
		CHECK(logged.lines == before);
		bool triggered = false;
		{
			const tapeloop::test::AllocationFailure failure(skip);
			setup.sequence->skip();
			triggered = failure.triggered();
		}
		const bool live = setup.phase() == AirPhase::Live;
		CHECK(setup.phase() != AirPhase::Outro);
		CHECK(setup.sequence->airRefusal() == (live ? AirRefusal::CannotPlay : AirRefusal::None));
		CHECK(logged.lines - before == (live ? 1 : 0));
		CHECK(setup.sequence->air().onAir() == !live);
		CHECK(setup.sequence->replayPlaying() == (live ? newer.id() : pair.id()));
		failed = failed || live;
		setup.sequence->programWentBlack();
		setup.sequence->setShown("a", true);
		if (!triggered) {
			CHECK_FALSE(live);
			break;
		}
	}
	CHECK(failed);

	// The clip loaded during the intro was shown, so the outro follows.
	REQUIRE(setup.sequence->putOnAir(pair.id()));
	CHECK(setup.sequence->playbackBytes() > 0);
	const int before = logged.lines;
	setup.sequence->skip();
	REQUIRE(setup.phase() == AirPhase::Source);
	{
		const tapeloop::test::AllocationFailure failure;
		setup.sequence->skip();
	}
	CHECK(setup.phase() == AirPhase::Outro);
	CHECK(setup.sequence->airRefusal() == AirRefusal::None);
	CHECK(logged.lines == before);
}

TEST_CASE_METHOD(ObsFixture, "a replay whose first source cannot be loaded after its intro plays the next one",
		 "[obs][sequence][air]")
{
	if (!tapeloop::test::kAllocationFailures) {
		SKIP("allocations cannot be made to fail in this build");
	}
	AirSetup setup;
	AirSettings air;
	air.intro = {AirMediaKind::Image, fileIn(setup.folder, "intro.png"), 20000ms};
	const Captured pair(setup.library, {"a", "b"}, 120);
	// Cued instead of the replay put on air, so that this one loads its clip during the intro.
	const Captured newer(setup.library, {"z"}, 2);
	setAir(*setup.sequence, air);
	const tapeloop::test::LogCounter logged("could be loaded");
	bool nextPlayed = false;
	for (size_t skip = 0;; ++skip) {
		CAPTURE(skip);
		REQUIRE(setup.sequence->putOnAir(pair.id()));
		REQUIRE(setup.phase() == AirPhase::Intro);
		setup.sequence->setShown("a", false);
		{
			const tapeloop::test::AllocationFailure failure;
			setup.sequence->setShown("a", true);
		}
		// Another try waits for the end of the intro.
		REQUIRE(setup.sequence->playbackBytes() == 0);
		REQUIRE(setup.phase() == AirPhase::Intro);
		bool triggered = false;
		{
			const tapeloop::test::AllocationFailure failure(skip);
			setup.sequence->skip();
			triggered = failure.triggered();
		}
		REQUIRE(setup.phase() == AirPhase::Source);
		CHECK(setup.sequence->air().shown() == AirPhase::Source);
		CHECK(setup.sequence->airRefusal() == AirRefusal::None);
		if (setup.sequence->state().source() == "b") {
			nextPlayed = true;
			CHECK(playing(*setup.sequence) == "b");
		}
		setup.sequence->programWentBlack();
		if (!triggered) {
			break;
		}
	}
	CHECK(nextPlayed);
	CHECK(logged.lines == 0);
}

TEST_CASE_METHOD(ObsFixture, "a part that ends as memory runs out never stays on air", "[obs][sequence][air]")
{
	if (!tapeloop::test::kAllocationFailures) {
		SKIP("allocations cannot be made to fail in this build");
	}
	AirSetup setup;
	// As long as the UUID of a source, so that every copy of one allocates.
	const std::string first = "1b1c7a52-3f0e-4a0b-9a53-0c4de2f1a7b8";
	const std::string second = "2b1c7a52-3f0e-4a0b-9a53-0c4de2f1a7b8";
	const Captured replay(setup.library, {first, second}, 2);
	AirSettings air;
	air.intro = {AirMediaKind::Video, fileIn(setup.folder, "intro.mp4")};
	setAir(*setup.sequence, air);
	obs_source_t *intro = setup.sequence->air().partSource(AirPhase::Intro);
	REQUIRE(intro);
	setLength(intro, 60000);
	bool fromIntro = true;
	bool skipped = true;
	SECTION("an intro skipped") {}
	SECTION("an intro that played out")
	{
		skipped = false;
	}
	SECTION("a source skipped")
	{
		fromIntro = false;
	}
	SECTION("a source that played out")
	{
		fromIntro = false;
		skipped = false;
	}
	for (size_t skip = 0;; ++skip) {
		CAPTURE(skip);
		const SignalCount started(intro, "media_started");
		REQUIRE(setup.sequence->putOnAir(replay.id()));
		REQUIRE(runUntil([&] { return started.value() > 0; }));
		if (!fromIntro) {
			setup.sequence->skip();
			REQUIRE(playing(*setup.sequence) == first);
		} else if (!skipped) {
			obs_source_media_ended(intro);
		}
		const uint64_t part = setup.sequence->state().token();
		const auto giveUp = std::chrono::steady_clock::now() + 10s;
		bool threw = false;
		bool triggered = false;
		{
			// Nothing of the test's own may allocate in here.
			const tapeloop::test::AllocationFailure failure(skip);
			try {
				if (skipped) {
					setup.sequence->skip();
				}
				while (setup.sequence->state().token() == part &&
				       std::chrono::steady_clock::now() < giveUp) {
					UiTasks::run();
					std::this_thread::sleep_for(1ms);
				}
			} catch (const std::bad_alloc &) {
				threw = true;
			}
			triggered = failure.triggered();
		}
		CHECK_FALSE(threw);
		REQUIRE(setup.sequence->state().token() != part);
		// Only what loads the next clip can fail: then the source after it plays, or the
		// replay is over.
		const bool live = setup.phase() == AirPhase::Live;
		CHECK((live || setup.phase() == AirPhase::Source));
		CHECK_FALSE((live && fromIntro));
		CHECK(setup.sequence->air().shown() == setup.phase());
		CHECK(setup.sequence->air().onAir() == !live);
		CHECK(setup.sequence->airRefusal() == AirRefusal::None);
		setup.sequence->programWentBlack();
		if (!triggered) {
			CHECK_FALSE(live);
			break;
		}
	}
}

TEST_CASE_METHOD(ObsFixture, "a closed sequence goes back to live and forgets its list until opened", "[obs][sequence]")
{
	registerReplaySource({});
	const UiTasks ui;
	ReplayLibrary library;
	ReplayStore store;
	std::optional<SequencePlayer> sequence(std::in_place, library, store);
	REQUIRE(sequence->player());

	const Captured captured(library, {"a", "b"}, 120);
	sequence->setEntries({{"b", true}, {"a", false}});
	REQUIRE(sequence->putOnAir(captured.id()));
	CHECK(playing(*sequence) == "b");

	sequence->close();
	CHECK(sequence->closed());
	CHECK(sequence->state().phase() == AirPhase::Live);
	CHECK(sequence->state().sequence().entries().empty());
	REQUIRE(playerUntil(*sequence, [](const PlayerState &state) { return !state.loaded; }));
	CHECK_FALSE(sequence->putOnAir(captured.id()));
	CHECK(sequence->state().phase() == AirPhase::Live);

	sequence->open();
	CHECK_FALSE(sequence->closed());
	REQUIRE(sequence->putOnAir(captured.id()));
	CHECK(keysOf(*sequence) == std::vector<std::string>{"a", "b"});
	CHECK(playing(*sequence) == "a");

	sequence.reset();
	obs_wait_for_destroy_queue();
}

TEST_CASE_METHOD(ObsFixture, "an end that reaches the UI thread after the sequence is gone does nothing",
		 "[obs][sequence]")
{
	registerReplaySource({});
	const UiTasks ui;
	ReplayLibrary library;
	ReplayStore store;
	// On the heap, so that a sanitizer sees a use once it is gone.
	auto sequence = std::make_unique<SequencePlayer>(library, store);
	REQUIRE(sequence->player());

	// A clip of a sixth of a second plays out by itself, and its end waits for the UI
	// thread.
	const Captured captured(library, {"a"}, 2);
	REQUIRE(sequence->putOnAir(captured.id()));
	REQUIRE(waitFor([] { return UiTasks::pending() > 0; }, 10s));
	sequence.reset();
	obs_wait_for_destroy_queue();
	CHECK(UiTasks::run() == 1);
}

TEST_CASE_METHOD(ObsFixture, "the size set for the decoded cache reaches the clips the sequence loads",
		 "[obs][sequence]")
{
	constexpr size_t kMiB = size_t{1} << 20;
	// Declared before the source, whose decoding thread writes it until it is destroyed.
	std::atomic<int64_t> newest{-1};
	registerReplaySource(
		[&newest](bool) -> std::unique_ptr<PictureDecoder> { return std::make_unique<NewestDecoder>(newest); },
		tapeloop::obs::PlayerMemory{{0, 8192 * kMiB}, tapeloop::FrameMemory::System});
	const UiTasks ui;
	EventHost host;
	CaptureManager manager(host);
	ReplayLibrary library;
	const Captured first(library, {"a"}, 2);
	std::optional<SequencePlayer> sequence(std::in_place, library, manager.store());
	REQUIRE(sequence->player());
	const tapeloop::obs::ReplayPlayer &player = *sequence->player();
	tapeloop::obs::ManagerDockBackend backend(manager, &*sequence);
	const auto takes = [&](size_t mib) {
		return waitFor([&] { return player.cacheBytes() == mib * kMiB; }, 10s);
	};

	// The dock offers the sizes of the player's machine, or of this one without a player.
	CHECK(backend.decodedCacheBounds().leastMiB == 128);
	CHECK(backend.decodedCacheBounds().mostMiB == 2048);
	CHECK(tapeloop::obs::ManagerDockBackend(manager).decodedCacheBounds().mostMiB ==
	      tapeloop::decodedCacheBounds(tapeloop::FrameMemory::System, {0, manager.physicalMemory()}).mostMiB);

	sequence->cueCurrent();
	REQUIRE(sequence->cuedReplay() == first.id());
	CHECK(takes(512));

	tapeloop::BufferSettings settings = backend.settings();
	settings.decodedCacheMiB = 1024;
	backend.setSettings(settings);
	// The replay cued before keeps its own.
	const uint64_t cued = player.state().clip;
	sequence->cueCurrent();
	CHECK(player.state().clip == cued);
	CHECK(player.cacheBytes() == 512 * kMiB);
	const Captured second(library, {"a"}, 2);
	sequence->cueCurrent();
	REQUIRE(sequence->cuedReplay() == second.id());
	CHECK(takes(1024));

	const OBSDataAutoRelease collection = obs_data_create();
	manager.save(collection);

	// More than the computer allows is kept in the settings and bounded in the player.
	settings.decodedCacheMiB = 8192;
	backend.setSettings(settings);
	const Captured third(library, {"a"}, 2);
	sequence->cueCurrent();
	CHECK(takes(2048));
	CHECK(backend.settings().decodedCacheMiB == 8192);

	// The next collection starts from the default until it loads its own.
	handleAirEvent(AirEvent::CollectionChanging, *sequence, manager);
	handleAirEvent(AirEvent::CollectionCleanup, *sequence, manager);
	handleAirEvent(AirEvent::CollectionChanged, *sequence, manager);
	REQUIRE(sequence->cuedReplay() == third.id());
	CHECK(takes(512));
	tapeloop::obs::loadCollection(collection, *sequence, manager);
	const Captured fourth(library, {"a"}, 2);
	sequence->cueCurrent();
	REQUIRE(sequence->cuedReplay() == fourth.id());
	CHECK(takes(1024));

	sequence.reset();
	obs_wait_for_destroy_queue();
}

TEST_CASE_METHOD(ObsFixture, "a replay put on air while written plays its next sources from its files",
		 "[obs][sequence]")
{
	// Declared before the source, whose decoding thread writes it until it is destroyed.
	std::atomic<int64_t> newest{-1};
	registerReplaySource(
		[&newest](bool) -> std::unique_ptr<PictureDecoder> { return std::make_unique<NewestDecoder>(newest); });
	const UiTasks ui;
	const TempDirectory folder;
	ReplayLibrary library;
	ReplayStore store;
	std::optional<SequencePlayer> sequence(std::in_place, library, store);
	REQUIRE(sequence->player());

	Gops first = makeGops(120);
	Gops second = makeGops(120, 1000);
	std::optional<tapeloop::ReplayCapture> capture(
		captureOf(folder.path(), {sourceOf("a", first), sourceOf("b", second)}));
	const uint64_t id = library.addCaptured(*capture, "Broadcast");
	REQUIRE(sequence->putOnAir(id));
	CHECK(playing(*sequence) == "a");

	tapeloop::WrittenReplay written = tapeloop::ReplayWriter().write(*capture);
	REQUIRE(library.stored(id, written.manifest, std::move(written.index)));
	// The buffers let go of the GOPs.
	capture.reset();
	first.clear();
	second.clear();
	sequence->skip();
	CHECK(playing(*sequence) == "b");
	CHECK(waitFor([&] { return newest.load() >= 1000; }, 10s));

	sequence.reset();
	obs_wait_for_destroy_queue();
}

TEST_CASE_METHOD(ObsFixture, "a source on air while its replay is written plays on from the files", "[obs][sequence]")
{
	// Declared before the source, whose decoding thread writes it until it is destroyed.
	std::atomic<int64_t> newest{-1};
	registerReplaySource(
		[&newest](bool) -> std::unique_ptr<PictureDecoder> { return std::make_unique<NewestDecoder>(newest); });
	const UiTasks ui;
	const TempDirectory folder;
	ReplayLibrary library;
	ReplayStore store;
	std::optional<SequencePlayer> sequence(std::in_place, library, store);
	REQUIRE(sequence->player());

	// A replay of one source, the whole replay of a one camera match.
	Gops gops = makeGops(120);
	const Nanoseconds late = gops[110]->startTime();
	std::optional<tapeloop::ReplayCapture> capture(captureOf(folder.path(), {sourceOf("a", gops)}));
	const uint64_t id = library.addCaptured(*capture, "Broadcast");
	REQUIRE(sequence->putOnAir(id));
	CHECK(playing(*sequence) == "a");

	tapeloop::WrittenReplay written = tapeloop::ReplayWriter().write(*capture);
	REQUIRE(library.stored(id, written.manifest, std::move(written.index)));
	// The buffer lets go of the GOPs while the source plays.
	capture.reset();
	gops.clear();
	sequence->player()->seek(late);
	CHECK(waitFor([&] { return newest.load() >= 110 * tapeloop::test::kGopLength; }, 10s));

	sequence.reset();
	obs_wait_for_destroy_queue();
}

TEST_CASE_METHOD(ObsFixture, "a source on air reads its files as soon as the store has written them", "[obs][sequence]")
{
	// Declared before the source, whose decoding thread writes it until it is destroyed.
	std::atomic<int64_t> newest{-1};
	registerReplaySource(
		[&newest](bool) -> std::unique_ptr<PictureDecoder> { return std::make_unique<NewestDecoder>(newest); });
	const UiTasks ui;
	const TempDirectory folder;
	ReplayLibrary library;
	ReplayStore store;
	std::optional<SequencePlayer> sequence(std::in_place, library, store);
	REQUIRE(sequence->player());

	Gops gops = makeGops(120);
	const Nanoseconds late = gops[110]->startTime();
	tapeloop::ReplayCapture capture = captureOf(folder.path(), {sourceOf("a", gops)});
	const uint64_t id = library.addCaptured(capture, "Broadcast");
	REQUIRE(sequence->putOnAir(id));
	CHECK(playing(*sequence) == "a");

	// The buffer lets go of the GOPs while the store writes them, and the store once they
	// are written, before anyone has taken in that they are.
	store.write(std::move(capture), library.find(id)->files);
	gops.clear();
	store.waitUntilIdle();
	sequence->player()->seek(late);
	CHECK(waitFor([&] { return newest.load() >= 110 * tapeloop::test::kGopLength; }, 10s));

	sequence.reset();
	obs_wait_for_destroy_queue();
}

TEST_CASE_METHOD(ObsFixture, "a replay on air plays on from the captures waiting to be written", "[obs][sequence]")
{
	// Declared before the source, whose decoding thread writes it until it is destroyed.
	std::atomic<int64_t> newest{-1};
	registerReplaySource(
		[&newest](bool) -> std::unique_ptr<PictureDecoder> { return std::make_unique<NewestDecoder>(newest); });
	const UiTasks ui;
	const TempDirectory folder;
	ReplayLibrary library;
	HeldStore held(folder);
	std::optional<SequencePlayer> sequence(std::in_place, library, held.store);
	REQUIRE(sequence->player());

	Gops gops = makeGops(120);
	const Nanoseconds late = gops[110]->startTime();
	tapeloop::ReplayCapture capture = captureOf(folder.path(), {sourceOf("a", gops)});
	const uint64_t id = library.addCaptured(capture, "Broadcast");
	REQUIRE(sequence->putOnAir(id));
	CHECK(playing(*sequence) == "a");
	const uint64_t onAir = held.store.write(std::move(capture), library.find(id)->files);
	const uint64_t other = held.store.write(captureOf(folder.path(), {sourceOf("c", makeGops(2, 9000))}, "other"));
	held.store.write(captureOf(folder.path(), {sourceOf("c", makeGops(2, 9500))}, "newest"));

	// The buffer lets go of the GOPs, and the writes have no room: only the capture keeps
	// what is on air.
	gops.clear();
	REQUIRE(sequence->replayPlaying() == id);
	const std::vector<uint64_t> keep{onAir};
	CHECK(held.store.dropWaiting(0, {}, keep) == 1);
	const std::vector<tapeloop::StoreResult> dropped = held.store.poll();
	REQUIRE(dropped.size() == 1);
	CHECK(dropped[0].ticket == other);

	sequence->player()->seek(late);
	CHECK(waitFor([&] { return newest.load() >= 110 * tapeloop::test::kGopLength; }, 10s));
	CHECK(playing(*sequence) == "a");
	CHECK_FALSE(library.find(id)->files->get());

	held.stall.release();
	held.store.waitUntilIdle();
	CHECK(library.find(id)->files->get());
	sequence.reset();
	obs_wait_for_destroy_queue();
}

TEST_CASE_METHOD(ObsFixture, "a replay whose write was dropped plays from the buffer", "[obs][sequence]")
{
	// Declared before the source, whose decoding thread writes it until it is destroyed.
	std::atomic<int64_t> newest{-1};
	registerReplaySource(
		[&newest](bool) -> std::unique_ptr<PictureDecoder> { return std::make_unique<NewestDecoder>(newest); });
	const UiTasks ui;
	const TempDirectory folder;
	ReplayLibrary library;
	HeldStore held(folder);
	std::optional<SequencePlayer> sequence(std::in_place, library, held.store);
	REQUIRE(sequence->player());

	// The buffer, which still holds the GOPs.
	const Gops gops = makeGops(120);
	const Nanoseconds late = gops[110]->startTime();
	tapeloop::ReplayCapture capture = captureOf(folder.path(), {sourceOf("a", gops)});
	const uint64_t id = library.addCaptured(capture, "Broadcast");
	const uint64_t ticket = held.store.write(std::move(capture), library.find(id)->files);
	held.store.write(captureOf(folder.path(), {sourceOf("c", makeGops(2, 9000))}, "newer"));
	REQUIRE(held.store.dropWaiting(0, {}) == 1);
	const std::vector<tapeloop::StoreResult> dropped = held.store.poll();
	REQUIRE(dropped.size() == 1);
	CHECK(dropped[0].ticket == ticket);
	REQUIRE(library.notSaved(id, dropped[0].error));

	REQUIRE(sequence->putOnAir(id));
	CHECK(playing(*sequence) == "a");
	sequence->player()->seek(late);
	CHECK(waitFor([&] { return newest.load() >= 110 * tapeloop::test::kGopLength; }, 10s));
	CHECK(playing(*sequence) == "a");
	CHECK_FALSE(library.find(id)->files->get());

	sequence.reset();
	obs_wait_for_destroy_queue();
}

TEST_CASE_METHOD(ObsFixture, "a replay's sources are known once it is read, and no other's until then",
		 "[obs][sequence][air]")
{
	SlowSetup setup;
	SequencePlayer &sequence = *setup.sequence;
	const auto known = [&] {
		return sequence.replaySources().size();
	};
	sequence.cueCurrent();
	REQUIRE(known() == 1);

	SECTION("picked off air")
	{
		setup.pickFound();
	}
	SECTION("picked while another one is on air")
	{
		setup.putOnAir();
		setup.pickFound();
		CHECK(known() == 1);
		sequence.takeOffAir();
		REQUIRE(setup.phase() == AirPhase::Live);
	}
	CHECK(known() == 0);
	CHECK(holdsFor(50ms, [&] { return known() == 0; }));

	HeldRead::letGo();
	CHECK(runUntil([&] { return known() == 1; }));

	// One that cannot be read has none, before and after that is known.
	const uint64_t reads = setup.store.readsDone();
	REQUIRE(setup.library.pick(addFound(setup.library, "missing.tlr")));
	sequence.cueCurrent();
	CHECK(known() == 0);
	REQUIRE(waitFor([&] { return setup.store.readsDone() > reads; }, 10s));
	CHECK(holdsFor(50ms, [&] { return known() == 0; }));
}

TEST_CASE_METHOD(ObsFixture, "a source without a key is not in the sequence, and of two with one key the first is",
		 "[obs][sequence][air]")
{
	AirSetup setup;
	SECTION("next to one with a key")
	{
		pickEdited(setup, {"0", "a", "b"}, [](ReplayIndex &index) {
			index.sources[0].key.clear();
			index.sources[2].key = "a";
			// In a file of its own: two GOPs in one place make an index unreadable.
			for (tapeloop::StoredGop &gop : index.sources[2].gops) {
				++gop.segment;
			}
		});
		const auto sources = setup.sequence->replaySources();
		REQUIRE(sources.size() == 1);
		CHECK(sources[0].key == "a");
		CHECK(sources[0].name == "Camera a");
		CHECK(setup.sequence->cuedReplay() == setup.library.current());
		CHECK(setup.sequence->cuedSource() == "a");
	}
	SECTION("alone")
	{
		pickEdited(setup, {"0"}, [](ReplayIndex &index) { index.sources[0].key.clear(); });
		CHECK(setup.sequence->replaySources().empty());
		CHECK(setup.sequence->cuedReplay() == 0);
		CHECK_FALSE(setup.sequence->putOnAir(setup.library.current()));
	}
}

TEST_CASE_METHOD(ObsFixture, "the names of a replay's sources are cut before anything compares them",
		 "[obs][sequence][air]")
{
	AirSetup setup;
	// The longest the format has, and alike up to the end.
	const std::string name(65'535, 'x');
	pickEdited(setup, {"0", "1", "2"}, [&](ReplayIndex &index) {
		index.sources[0].name = name.substr(1) + "b";
		index.sources[1].name = name.substr(1) + "a";
		index.sources[2].name = name.substr(0, tapeloop::kMaxSourceNameBytes - 1) + "\xC3\xB1";
	});
	const auto sources = setup.sequence->replaySources();
	REQUIRE(sources.size() == 3);
	// The one cut before its last character is the shortest; the other two are now alike and
	// stay in the order of the file.
	CHECK(sources[0].key == "2");
	CHECK(sources[0].name == name.substr(0, tapeloop::kMaxSourceNameBytes - 1));
	CHECK(sources[1].key == "0");
	CHECK(sources[1].name == name.substr(0, tapeloop::kMaxSourceNameBytes));
	CHECK(sources[2].key == "1");
	CHECK(sources[2].name == name.substr(0, tapeloop::kMaxSourceNameBytes));
}

TEST_CASE_METHOD(ObsFixture, "a replay's sources go by name regardless of case, and equal names as in the file",
		 "[obs][sequence][air]")
{
	AirSetup setup;
	// Only ASCII letters have a case here. The underscore is between the two cases.
	const std::vector<std::string> names = {"\xC3\xB1", "beta", "Zulu", "Beta", "_", "BETA 2", "\xC3\x91", "alpha"};
	pickEdited(setup, {"0", "1", "2", "3", "4", "5", "6", "7"}, [&](ReplayIndex &index) {
		for (size_t i = 0; i < names.size(); ++i) {
			index.sources[i].name = names[i];
		}
	});
	std::string order;
	for (const tapeloop::ReplaySource &source : setup.sequence->replaySources()) {
		order += source.key;
		CHECK(source.name == names[std::stoul(source.key)]);
	}
	CHECK(order == "47135260");
}

TEST_CASE_METHOD(ObsFixture, "a replay whose write was dropped cannot be read once the buffer lets go of it",
		 "[obs][sequence][air]")
{
	registerReplaySource({});
	const UiTasks ui;
	const TempDirectory folder;
	ReplayLibrary library;
	HeldStore held(folder);
	std::optional<SequencePlayer> sequence(std::in_place, library, held.store);
	REQUIRE(sequence->player());

	Gops gops = makeGops(120);
	tapeloop::ReplayCapture capture = captureOf(folder.path(), {sourceOf("a", gops)});
	const uint64_t id = library.addCaptured(capture, "Broadcast");
	held.store.write(std::move(capture), library.find(id)->files);
	held.store.write(captureOf(folder.path(), {sourceOf("c", makeGops(2, 9000))}, "newer"));
	REQUIRE(held.store.dropWaiting(0, {}) == 1);
	const std::vector<tapeloop::StoreResult> dropped = held.store.poll();
	REQUIRE(dropped.size() == 1);
	REQUIRE(library.notSaved(id, dropped[0].error));
	SECTION("not looked at before") {}
	SECTION("looked at while the buffer held it")
	{
		// With its source not shown, so that the player holds none of its GOPs.
		sequence->setEntries({{"a", false}});
		sequence->cueCurrent();
		sequence->setEntries({{"a", true}});
		CHECK(sequence->replaySources().size() == 1);
	}

	gops.clear();
	REQUIRE(library.releaseExpired() == 1);
	sequence->cueCurrent();
	CHECK(sequence->replaySources().empty());
	const tapeloop::test::LogCounter logged("cannot be read, so it cannot go on air");
	CHECK_FALSE(sequence->putOnAir(id));
	CHECK(sequence->airRefusal() == AirRefusal::Unreadable);
	CHECK(logged.lines == 1);
	// It has no file, so nothing is read and no later answer changes this one.
	CHECK(holdsFor(100ms, [&] {
		return sequence->airRefusal() == AirRefusal::Unreadable && held.store.readsDone() == 0;
	}));
	CHECK_FALSE(sequence->putOnAir(id));
	CHECK(sequence->airRefusal() == AirRefusal::Unreadable);
	CHECK(channelName().empty());

	sequence.reset();
	obs_wait_for_destroy_queue();
}

TEST_CASE_METHOD(ObsFixture, "a replay goes on air through its intro and outro and back to live, in order",
		 "[obs][sequence][air]")
{
	registerReplaySource({});
	registerFade();
	const UiTasks ui;
	const TempDirectory folder;
	ReplayLibrary library;
	ReplayStore store;
	std::optional<SequencePlayer> sequence(std::in_place, library, store);
	REQUIRE(sequence->player());

	AirSettings air;
	air.intro = {AirMediaKind::Video, fileIn(folder, "intro.mp4")};
	air.into.duration = 100ms;
	air.outro = {AirMediaKind::Image, fileIn(folder, "outro.png"), 500ms};
	air.back.duration = 100ms;
	setAir(*sequence, air);
	obs_source_t *intro = sequence->air().partSource(AirPhase::Intro);
	REQUIRE(intro);
	REQUIRE(sequence->air().partSource(AirPhase::Outro));
	setLength(intro, 60000);
	// Connected after the composition's own, so it counts once the composition saw it.
	std::optional<SignalCount> started(std::in_place, intro, "media_started");

	// Clips of a sixth of a second, which play out by themselves.
	const Captured captured(library, {"a"}, 2);
	CHECK(channelName().empty());
	REQUIRE(sequence->putOnAir(captured.id()));
	CHECK(sequence->state().phase() == AirPhase::Intro);
	CHECK(channelName() == "Tapeloop in");
	CHECK(shownName() == "Tapeloop intro");
	// Its first source waits for the intro to end.
	CHECK(playerUntil(*sequence, [](const PlayerState &state) { return state.loaded; }));
	REQUIRE(runUntil([&] { return started->value() > 0; }));
	CHECK(sequence->state().phase() == AirPhase::Intro);
	const PlayerState waiting = sequence->player()->state();
	CHECK_FALSE(waiting.playing);
	CHECK(waiting.frame == 0);

	obs_source_media_ended(intro);
	REQUIRE(runUntil([&] { return sequence->state().phase() != AirPhase::Intro; }));
	CHECK(sequence->state().phase() == AirPhase::Source);
	CHECK(channelName() == "Tapeloop in");
	CHECK(shownName() == "Tapeloop replay");
	CHECK(sequence->playbackBytes() > 0);

	REQUIRE(runUntil([&] { return sequence->state().phase() != AirPhase::Source; }));
	const auto outroShown = std::chrono::steady_clock::now();
	CHECK(sequence->state().phase() == AirPhase::Outro);
	CHECK(channelName() == "Tapeloop in");
	CHECK(shownName() == "Tapeloop outro");
	REQUIRE(playerUntil(*sequence, [](const PlayerState &state) { return !state.loaded; }));
	CHECK(sequence->playbackBytes() == 0);

	REQUIRE(runUntil([&] { return sequence->state().phase() != AirPhase::Outro; }));
	CHECK(std::chrono::steady_clock::now() - outroShown >= 450ms);
	CHECK(sequence->state().phase() == AirPhase::Live);
	CHECK(sequence->air().leaving());
	CHECK(channelName() == "Tapeloop out");

	REQUIRE(runUntil([&] { return !sequence->air().onAir(); }));
	CHECK(channelName().empty());
	CHECK_FALSE(sequence->air().leaving());

	started.reset();
	sequence.reset();
	obs_wait_for_destroy_queue();
}

TEST_CASE_METHOD(ObsFixture, "an intro ends only after it started on air", "[obs][sequence][air]")
{
	registerReplaySource({});
	registerFade();
	const UiTasks ui;
	const TempDirectory folder;
	ReplayLibrary library;
	ReplayStore store;
	std::optional<SequencePlayer> sequence(std::in_place, library, store);
	REQUIRE(sequence->player());

	AirSettings air;
	air.intro = {AirMediaKind::Video, fileIn(folder, "intro.mp4")};
	setAir(*sequence, air);
	obs_source_t *intro = sequence->air().partSource(AirPhase::Intro);
	REQUIRE(intro);
	setLength(intro, 60000);
	std::optional<SignalCount> started(std::in_place, intro, "media_started");

	const Captured captured(library, {"a"}, 120);
	{
		const TicksHeld held;
		REQUIRE(sequence->putOnAir(captured.id()));
		// The end a video taken off air earlier sends late, before it started again.
		obs_source_media_ended(intro);
	}
	REQUIRE(runUntil([&] { return started->value() > 0; }));
	CHECK(holdsFor(300ms, [&] { return sequence->state().phase() == AirPhase::Intro; }));

	obs_source_media_ended(intro);
	REQUIRE(runUntil([&] { return sequence->state().phase() != AirPhase::Intro; }));
	CHECK(playing(*sequence) == "a");

	started.reset();
	sequence.reset();
	obs_wait_for_destroy_queue();
}

TEST_CASE_METHOD(ObsFixture, "a video intro or outro ends by its length when its end never comes",
		 "[obs][sequence][air]")
{
	registerReplaySource({});
	registerFade();
	const UiTasks ui;
	const TempDirectory folder;
	ReplayLibrary library;
	ReplayStore store;
	std::optional<SequencePlayer> sequence(std::in_place, library, store);
	REQUIRE(sequence->player());

	AirSettings air;
	air.intro = {AirMediaKind::Video, fileIn(folder, "intro.mp4")};
	air.outro = {AirMediaKind::Video, fileIn(folder, "outro.mp4")};
	setAir(*sequence, air);
	REQUIRE(sequence->air().partSource(AirPhase::Intro));
	REQUIRE(sequence->air().partSource(AirPhase::Outro));
	openAfter(sequence->air().partSource(AirPhase::Outro), 600000);
	const tapeloop::test::LogCounter unplayable("could not be played");
	setLength(sequence->air().partSource(AirPhase::Intro), 300);

	const Captured captured(library, {"a"}, 2);
	const auto start = std::chrono::steady_clock::now();
	REQUIRE(sequence->putOnAir(captured.id()));
	// Its length and two seconds more, counted from when it started.
	REQUIRE(runUntil([&] { return sequence->state().phase() != AirPhase::Intro; }));
	const auto introTime = std::chrono::steady_clock::now() - start;
	CHECK(introTime >= 2300ms);
	CHECK(introTime < 4500ms);
	CHECK(sequence->air().unplayableIntro().empty());

	// One still opening its file, which says nothing of its time either, gets five seconds.
	REQUIRE(runUntil([&] { return sequence->state().phase() == AirPhase::Outro; }));
	const auto outroShown = std::chrono::steady_clock::now();
	REQUIRE(runUntil([&] { return sequence->state().phase() != AirPhase::Outro; }));
	CHECK(std::chrono::steady_clock::now() - outroShown >= 4900ms);
	CHECK(sequence->state().phase() == AirPhase::Live);
	CHECK(sequence->air().unplayableOutro() == air.outro.path);
	CHECK(sequence->air().unplayableIntro().empty());
	CHECK(unplayable.lines == 1);

	sequence.reset();
	obs_wait_for_destroy_queue();
}

TEST_CASE_METHOD(ObsFixture, "a replay cut short goes through its outro, and closed goes off air at once",
		 "[obs][sequence][air]")
{
	registerReplaySource({});
	registerFade();
	const UiTasks ui;
	const TempDirectory folder;
	ReplayLibrary library;
	ReplayStore store;
	std::optional<SequencePlayer> sequence(std::in_place, library, store);
	REQUIRE(sequence->player());

	AirSettings air;
	air.intro = {AirMediaKind::Image, fileIn(folder, "intro.png"), 500ms};
	air.outro = {AirMediaKind::Image, fileIn(folder, "outro.png"), 20000ms};
	setAir(*sequence, air);

	const Captured captured(library, {"a"}, 120);
	REQUIRE(sequence->putOnAir(captured.id()));
	CHECK(sequence->state().phase() == AirPhase::Intro);
	REQUIRE(runUntil([&] { return sequence->state().phase() == AirPhase::Source; }));
	CHECK(playing(*sequence) == "a");
	sequence->takeOffAir();
	CHECK(sequence->state().phase() == AirPhase::Outro);
	CHECK(shownName() == "Tapeloop outro");
	REQUIRE(playerUntil(*sequence, [](const PlayerState &state) { return !state.loaded; }));
	sequence->takeOffAir();
	CHECK(sequence->state().phase() == AirPhase::Live);
	CHECK(channelName() == "Tapeloop out");
	REQUIRE(runUntil([&] { return !sequence->air().onAir(); }));

	REQUIRE(sequence->putOnAir(captured.id()));
	REQUIRE(runUntil([&] { return sequence->state().phase() == AirPhase::Source; }));
	CHECK(playing(*sequence) == "a");
	// Neither the outro nor the way back: the collection they were shown over goes away.
	sequence->close();
	CHECK(sequence->state().phase() == AirPhase::Live);
	CHECK_FALSE(sequence->air().onAir());
	CHECK(channelName().empty());
	REQUIRE(playerUntil(*sequence, [](const PlayerState &state) { return !state.loaded; }));
	CHECK_FALSE(sequence->putOnAir(captured.id()));
	CHECK(channelName().empty());

	sequence->open();
	REQUIRE(sequence->putOnAir(captured.id()));
	CHECK(sequence->state().phase() == AirPhase::Intro);

	sequence.reset();
	obs_wait_for_destroy_queue();
}

TEST_CASE_METHOD(ObsFixture, "a replay whose channel another source takes goes back to live", "[obs][sequence][air]")
{
	registerReplaySource({});
	registerFade();
	const UiTasks ui;
	const TempDirectory folder;
	ReplayLibrary library;
	ReplayStore store;
	std::optional<SequencePlayer> sequence(std::in_place, library, store);
	REQUIRE(sequence->player());

	// The outro stays off the channel too: it would take it back from the other source.
	AirSettings air;
	air.outro = {AirMediaKind::Image, fileIn(folder, "outro.png"), 20000ms};
	setAir(*sequence, air);

	const Captured captured(library, {"a"}, 120);
	REQUIRE(sequence->putOnAir(captured.id()));
	CHECK(playing(*sequence) == "a");
	const uint64_t onAir = sequence->player()->state().clip;

	const OBSSourceAutoRelease other =
		obs_source_create_private(tapeloop::test::kTestPatternId, "Another plugin", nullptr);
	REQUIRE(other);
	obs_set_output_source(kAirChannel, other);
	REQUIRE(runUntil([&] { return sequence->state().phase() == AirPhase::Live; }));
	CHECK_FALSE(sequence->air().onAir());
	CHECK(channelName() == "Another plugin");
	CHECK(cuedOn(*sequence, captured.id(), "a", onAir));
	CHECK(channelName() == "Another plugin");

	// The channel is the other source's until it lets go.
	CHECK_FALSE(sequence->putOnAir(captured.id()));
	CHECK(channelName() == "Another plugin");
	obs_set_output_source(kAirChannel, nullptr);
	REQUIRE(sequence->putOnAir(captured.id()));
	CHECK(channelName() == "Tapeloop in");

	sequence.reset();
	CHECK(channelName().empty());
	obs_wait_for_destroy_queue();
}

TEST_CASE_METHOD(ObsFixture, "a replay put on air during the way back stays on air", "[obs][sequence][air]")
{
	registerReplaySource({});
	registerFade();
	const UiTasks ui;
	ReplayLibrary library;
	ReplayStore store;
	std::optional<SequencePlayer> sequence(std::in_place, library, store);
	REQUIRE(sequence->player());

	AirSettings air;
	air.back.duration = 1000ms;
	setAir(*sequence, air);

	const Captured captured(library, {"a", "b"}, 120);
	REQUIRE(sequence->putOnAir(captured.id()));
	CHECK(playing(*sequence) == "a");
	sequence->takeOffAir();
	CHECK(sequence->air().leaving());
	CHECK(channelName() == "Tapeloop out");
	// The way back fades out the last frame, whose clip still takes memory.
	CHECK(sequence->player()->state().loaded);
	CHECK(sequence->playbackBytes() > 0);
	// The dock lists them until the picture is gone.
	CHECK(sequence->replaySources().size() == 2);

	REQUIRE(sequence->putOnAir(captured.id()));
	CHECK_FALSE(sequence->air().leaving());
	CHECK(channelName() == "Tapeloop in");
	CHECK(holdsFor(1500ms, [&] {
		return sequence->state().phase() == AirPhase::Source && sequence->air().onAir() &&
		       channelName() == "Tapeloop in";
	}));
	CHECK(playing(*sequence) == "a");

	sequence.reset();
	obs_wait_for_destroy_queue();
}

TEST_CASE_METHOD(ObsFixture, "a replay put on air during another's way back is the one playing", "[obs][sequence][air]")
{
	registerFade();
	AirSetup setup;
	AirSettings air;
	air.back = {"", 20000ms};
	setup.sequence->setAir(air);
	const Captured other(setup.library, {"b"}, 120);
	setup.putOnAir();
	setup.sequence->takeOffAir();
	REQUIRE(setup.leaving());
	CHECK(setup.sequence->replayPlaying() == setup.captured.id());

	REQUIRE(setup.sequence->putOnAir(other.id()));
	CHECK(setup.sequence->replayPlaying() == other.id());
}

TEST_CASE_METHOD(ObsFixture, "a video intro put back on air during the way back starts over and plays out",
		 "[obs][sequence][air]")
{
	registerReplaySource({});
	registerFade();
	const UiTasks ui;
	const TempDirectory folder;
	ReplayLibrary library;
	ReplayStore store;
	std::optional<SequencePlayer> sequence(std::in_place, library, store);
	REQUIRE(sequence->player());

	AirSettings air;
	air.intro = {AirMediaKind::Video, fileIn(folder, "intro.mp4")};
	air.into.duration = 100ms;
	air.back.duration = 1000ms;
	setAir(*sequence, air);
	obs_source_t *intro = sequence->air().partSource(AirPhase::Intro);
	REQUIRE(intro);
	setLength(intro, 10000);
	std::optional<SignalCount> started(std::in_place, intro, "media_started");

	const Captured captured(library, {"a"}, 120);
	REQUIRE(sequence->putOnAir(captured.id()));
	REQUIRE(runUntil([&] { return started->value() == 1; }));
	sequence->takeOffAir();
	REQUIRE(sequence->air().leaving());
	CHECK(channelName() == "Tapeloop out");

	// It never goes inactive on the way from one transition to the other.
	REQUIRE(sequence->putOnAir(captured.id()));
	CHECK(shownName() == "Tapeloop intro");
	REQUIRE(runUntil([&] { return started->value() == 2; }));
	// Past the wait for a video that never starts, and short of its length.
	CHECK(holdsFor(5500ms, [&] { return sequence->state().phase() == AirPhase::Intro; }));

	obs_source_media_ended(intro);
	REQUIRE(runUntil([&] { return sequence->state().phase() == AirPhase::Source; }));

	started.reset();
	sequence.reset();
	obs_wait_for_destroy_queue();
}

TEST_CASE_METHOD(ObsFixture, "a video intro put on air just as the way back ends starts over", "[obs][sequence][air]")
{
	registerReplaySource({});
	registerFade();
	const UiTasks ui;
	const TempDirectory folder;
	ReplayLibrary library;
	ReplayStore store;
	std::optional<SequencePlayer> sequence(std::in_place, library, store);
	REQUIRE(sequence->player());

	AirSettings air;
	air.intro = {AirMediaKind::Video, fileIn(folder, "intro.mp4")};
	air.into.duration = 100ms;
	air.back.duration = 100ms;
	setAir(*sequence, air);
	obs_source_t *intro = sequence->air().partSource(AirPhase::Intro);
	REQUIRE(intro);
	setLength(intro, 10000);
	std::optional<SignalCount> started(std::in_place, intro, "media_started");

	const Captured captured(library, {"a"}, 120);
	REQUIRE(sequence->putOnAir(captured.id()));
	REQUIRE(runUntil([&] { return started->value() == 1; }));
	sequence->takeOffAir();

	// The way back ended, which the UI thread has yet to hear, and libobs may not have seen
	// the intro go inactive.
	const OBSSourceAutoRelease out = obs_get_output_source(kAirChannel);
	REQUIRE(waitFor([&] { return !OBSSourceAutoRelease(obs_transition_get_source(out, OBS_TRANSITION_SOURCE_A)); },
			10s));
	REQUIRE(sequence->air().leaving());

	REQUIRE(sequence->putOnAir(captured.id()));
	REQUIRE(runUntil([&] { return started->value() >= 2; }));
	CHECK(holdsFor(5500ms, [&] { return sequence->state().phase() == AirPhase::Intro; }));

	started.reset();
	sequence.reset();
	obs_wait_for_destroy_queue();
}

// A replay with a video intro too long to end by itself, ready to go on air.
struct VideoIntroSetup : AirSetup {
	VideoIntroSetup()
	{
		AirSettings air;
		air.intro = {AirMediaKind::Video, fileIn(folder, "intro.mp4")};
		air.into.duration = 100ms;
		air.back.duration = 100ms;
		setAir(*sequence, air);
		intro = sequence->air().partSource(AirPhase::Intro);
		REQUIRE(intro);
		setLength(intro, 10000);
		started.emplace(intro, "media_started");
	}

	void playIntro()
	{
		putOnAir();
		REQUIRE(runUntil([&] { return started->value() == 1; }));
	}

	bool startedTwice()
	{
		return runUntil([&] { return started->value() == 2; });
	}

	obs_source_t *intro = nullptr;
	std::optional<SignalCount> started;
};

TEST_CASE_METHOD(ObsFixture, "a video intro put on air in the same tick as a cut starts over and plays out",
		 "[obs][sequence][air]")
{
	registerFade();
	VideoIntroSetup setup;
	setup.playIntro();
	{
		// No tick sees it go off air and come back.
		const TicksHeld held;
		setup.sequence->takeOffAir();
		setup.sequence->programWentBlack();
		REQUIRE_FALSE(setup.sequence->air().onAir());
		setup.putOnAir();
	}
	REQUIRE(setup.startedTwice());
	// Past the wait for a video that never starts, and short of its length.
	CHECK(holdsFor(5500ms, [&] { return setup.phase() == AirPhase::Intro; }));

	obs_source_media_ended(setup.intro);
	CHECK(runUntil([&] { return setup.phase() == AirPhase::Source; }));
}

TEST_CASE_METHOD(ObsFixture,
		 "a video intro put on air after a cut, with the tick past but not the sources, starts over",
		 "[obs][sequence][air]")
{
	registerFade();
	VideoIntroSetup setup;
	SourcesHeld sources;
	setup.playIntro();
	{
		const TicksHeld held;
		setup.sequence->takeOffAir();
		setup.sequence->programWentBlack();
		sources.holdWhen([] { return true; });
	}
	REQUIRE(sources.waitHeld());
	setup.putOnAir();
	sources.release();
	CHECK(setup.startedTwice());
}

TEST_CASE_METHOD(ObsFixture, "a video intro put on air as soon as a way back that held it is over starts over",
		 "[obs][sequence][air]")
{
	registerFade();
	VideoIntroSetup setup;
	setup.playIntro();
	setup.sequence->takeOffAir();
	REQUIRE(setup.leaving());

	// The tick that saw the end was over before the UI thread heard of it, so libobs saw the
	// intro go inactive and starts it again too, a tick apart.
	REQUIRE(runUntil([&] { return !setup.leaving(); }));
	setup.putOnAir();
	REQUIRE(runUntil([&] { return setup.started->value() >= 2; }));
	CHECK(holdsFor(5500ms, [&] { return setup.phase() == AirPhase::Intro; }));
}

TEST_CASE_METHOD(ObsFixture, "a video intro put on air two ticks after a cut, which libobs saw, starts once",
		 "[obs][sequence][air]")
{
	registerFade();
	VideoIntroSetup setup;
	SourcesHeld sources;
	setup.playIntro();
	sources.holdWhen([] { return true; });
	REQUIRE(sources.waitHeld());
	setup.sequence->programWentBlack();
	sources.holdWhen([passes = 0]() mutable { return ++passes == 2; });
	sources.release();
	REQUIRE(sources.waitHeld());
	setup.putOnAir();
	sources.release();
	REQUIRE(runUntil([&] { return setup.started->value() >= 2; }));
	waitForPasses(2);
	CHECK(setup.started->value() == 2);
}

TEST_CASE_METHOD(ObsFixture, "a video intro starts once when libobs saw nothing, or saw it go", "[obs][sequence][air]")
{
	registerFade();
	VideoIntroSetup setup;
	{
		// Nothing was on air for libobs to miss.
		const TicksHeld held;
		setup.sequence->programWentBlack();
		setup.putOnAir();
	}
	REQUIRE(runUntil([&] { return setup.started->value() >= 1; }));
	waitForPasses(2);
	CHECK(setup.started->value() == 1);

	setup.sequence->takeOffAir();
	setup.sequence->programWentBlack();
	waitForPasses(2);
	setup.putOnAir();
	REQUIRE(runUntil([&] { return setup.started->value() >= 2; }));
	waitForPasses(2);
	CHECK(setup.started->value() == 2);
}

TEST_CASE_METHOD(ObsFixture, "a replay goes on air with copies of the user's transitions, or else fades",
		 "[obs][sequence][air]")
{
	registerReplaySource({});
	registerFade();
	const UiTasks ui;
	const Catalog catalog;
	ReplayLibrary library;
	ReplayStore store;
	std::optional<SequencePlayer> sequence(std::in_place, library, store);
	REQUIRE(sequence->player());
	sequence->setTransitions(&catalog);

	AirSettings air;
	air.into = {"Swipe", 100ms};
	// One OBS has, of a kind no module registered.
	air.back = {"Ghost", 100ms};
	setAir(*sequence, air);

	const Captured captured(library, {"a"}, 120);
	REQUIRE(sequence->putOnAir(captured.id()));
	CHECK(channelName() == "Tapeloop in");
	CHECK(idOnChannel() == "fade_transition");
	CHECK(markerOnChannel() == 7);
	sequence->takeOffAir();
	CHECK(channelName() == "Tapeloop out");
	CHECK(idOnChannel() == "fade_transition");
	CHECK(markerOnChannel() == 0);
	REQUIRE(runUntil([&] { return !sequence->air().onAir(); }));

	// One OBS does not have.
	air.into.name = "Unknown";
	setAir(*sequence, air);
	REQUIRE(sequence->putOnAir(captured.id()));
	CHECK(channelName() == "Tapeloop in");
	CHECK(idOnChannel() == "fade_transition");
	CHECK(markerOnChannel() == 0);

	sequence.reset();
	obs_wait_for_destroy_queue();
}

// Past the quarter of a second a stand-in of OBS's stinger has without its media's length.
bool stingerPlays()
{
	return holdsFor(400ms, [] { return timeOnChannel() < 1.0f; });
}

TEST_CASE_METHOD(ObsFixture, "a transition with a length of its own runs it the first time, and after an edit in OBS",
		 "[obs][sequence][air]")
{
	registerReplaySource({});
	registerFade();
	registerStinger();
	const UiTasks ui;
	Catalog catalog;
	catalog.stinger = R"({"media_ms": 2000})";
	ReplayLibrary library;
	ReplayStore store;
	std::optional<SequencePlayer> sequence(std::in_place, library, store);
	REQUIRE(sequence->player());
	sequence->setTransitions(&catalog);

	AirSettings air;
	air.into = {"Stinger", 100ms};
	air.back = {"Stinger", 100ms};
	setAir(*sequence, air);

	const Captured captured(library, {"a"}, 120);
	REQUIRE(sequence->putOnAir(captured.id()));
	CHECK(idOnChannel() == kStingerId);
	CHECK(stingerPlays());
	sequence->takeOffAir();
	CHECK(channelName() == "Tapeloop out");
	CHECK(stingerPlays());
	REQUIRE(runUntil([&] { return !sequence->air().onAir(); }));

	// The same again with the instances already there.
	REQUIRE(sequence->putOnAir(captured.id()));
	CHECK(stingerPlays());
	sequence->takeOffAir();
	CHECK(stingerPlays());
	REQUIRE(runUntil([&] { return !sequence->air().onAir(); }));

	// The user edits it, with nothing to tell the composition but the next replay.
	catalog.stinger = R"({"media_ms": 3000, "marker": 9})";
	REQUIRE(sequence->putOnAir(captured.id()));
	CHECK(markerOnChannel() == 9);
	CHECK(stingerPlays());
	sequence->takeOffAir();
	CHECK(markerOnChannel() == 9);
	CHECK(stingerPlays());

	sequence.reset();
	obs_wait_for_destroy_queue();
}

TEST_CASE_METHOD(ObsFixture, "a replay waits for a transition's video to open only when it was just made",
		 "[obs][sequence][air]")
{
	registerReplaySource({});
	registerFade();
	registerStinger();
	const UiTasks ui;
	Catalog catalog;
	catalog.stinger = R"({"media_ms": 2000, "open_after_ms": 150})";
	ReplayLibrary library;
	ReplayStore store;
	std::optional<SequencePlayer> sequence(std::in_place, library, store);
	REQUIRE(sequence->player());
	sequence->setTransitions(&catalog);

	AirSettings air;
	air.into = {"Stinger", 100ms};
	setAir(*sequence, air);
	const Captured captured(library, {"a"}, 120);

	auto before = std::chrono::steady_clock::now();
	REQUIRE(sequence->putOnAir(captured.id()));
	const auto waited = std::chrono::steady_clock::now() - before;
	CHECK(stingerPlays());
	sequence->takeOffAir();
	REQUIRE(runUntil([&] { return !sequence->air().onAir(); }));

	// Made when the settings came, it has opened by the time a replay goes on air.
	catalog.stinger = R"({"media_ms": 2000, "open_after_ms": 150, "marker": 9})";
	setAir(*sequence, air);
	CHECK(holdsFor(300ms, [] { return true; }));
	before = std::chrono::steady_clock::now();
	REQUIRE(sequence->putOnAir(captured.id()));
	const auto opened = std::chrono::steady_clock::now() - before;
	CHECK(markerOnChannel() == 9);
	CHECK(opened < waited / 2);
	CHECK(stingerPlays());

	sequence.reset();
	obs_wait_for_destroy_queue();
}

// What the composition does to a stand-in stinger, which it keeps until it goes.
class WatchedStinger {
public:
	explicit WatchedStinger(obs_source_t *transition)
		: stinger_(*static_cast<const Stinger *>(obs_obj_get_data(transition))),
		  stops_(transition, "transition_stop")
	{
	}

	int stops() const noexcept { return stops_.value(); }
	bool plays() const { return stinger_.running && obs_source_active(stinger_.media); }
	bool stopped() const { return !stinger_.running && !obs_source_active(stinger_.media); }

private:
	const Stinger &stinger_;
	SignalCount stops_;
};

// A replay put on air through the stand-in, whose video takes a second, with an image for
// intro that is on air for the time given.
struct StingerOnAir {
	explicit StingerOnAir(std::chrono::milliseconds image)
	{
		registerReplaySource({});
		registerFade();
		registerStinger();
		catalog.stinger = R"({"media_ms": 1000})";
		sequence.emplace(library, store);
		REQUIRE(sequence->player());
		sequence->setTransitions(&catalog);

		AirSettings air;
		air.intro = {AirMediaKind::Image, fileIn(folder, "intro.png"), image};
		air.into = {"Stinger", 100ms};
		air.back = {"Stinger", 100ms};
		setAir(*sequence, air);

		REQUIRE(sequence->putOnAir(captured.id()));
		const OBSSourceAutoRelease channel = obs_get_output_source(kAirChannel);
		in.emplace(channel);
		REQUIRE(in->plays());
	}

	~StingerOnAir()
	{
		in.reset();
		out.reset();
		sequence.reset();
		obs_wait_for_destroy_queue();
	}

	StingerOnAir(const StingerOnAir &) = delete;
	StingerOnAir &operator=(const StingerOnAir &) = delete;
	StingerOnAir(StingerOnAir &&) = delete;
	StingerOnAir &operator=(StingerOnAir &&) = delete;

	void watchOut()
	{
		const OBSSourceAutoRelease channel = obs_get_output_source(kAirChannel);
		REQUIRE(std::string(obs_source_get_name(channel)) == "Tapeloop out");
		out.emplace(channel);
	}

	const UiTasks ui;
	const TempDirectory folder;
	Catalog catalog;
	ReplayLibrary library;
	ReplayStore store;
	const Captured captured{library, {"a"}, 120};
	std::optional<SequencePlayer> sequence;
	std::optional<WatchedStinger> in;
	std::optional<WatchedStinger> out;
};

TEST_CASE_METHOD(ObsFixture, "a part that ends under a transition stops it", "[obs][sequence][air]")
{
	StingerOnAir air(500ms);
	REQUIRE(runUntil([&] { return air.sequence->state().phase() == AirPhase::Source; }));
	// Short of its length, the video's and a quarter of a second, so the part did this.
	CHECK(air.in->stops() == 1);
	CHECK(air.in->stopped());
	CHECK(shownName() == "Tapeloop replay");
	CHECK(holdsFor(1000ms, [&] { return air.in->stops() == 1; }));
}

TEST_CASE_METHOD(ObsFixture, "a skip during a transition stops it at once", "[obs][sequence][air]")
{
	StingerOnAir air(20000ms);
	air.sequence->skip();
	CHECK(air.sequence->state().phase() == AirPhase::Source);
	CHECK(shownName() == "Tapeloop replay");
	CHECK(air.in->stops() == 1);
	CHECK(air.in->stopped());
}

TEST_CASE_METHOD(ObsFixture, "a replay taken off air during a transition stops it and goes back at once",
		 "[obs][sequence][air]")
{
	StingerOnAir air(20000ms);
	air.sequence->takeOffAir();
	air.watchOut();
	CHECK(air.in->stops() == 1);
	CHECK(air.in->stopped());
	CHECK(air.out->stops() == 0);
	CHECK(air.out->plays());

	// The way back runs out by itself, which leaving the air does not repeat.
	REQUIRE(runUntil([&] { return !air.sequence->air().onAir(); }));
	CHECK(air.out->stops() == 1);
	CHECK(air.out->stopped());
	CHECK(air.in->stops() == 1);
}

TEST_CASE_METHOD(ObsFixture, "a replay put back on air during the way back stops it at once", "[obs][sequence][air]")
{
	StingerOnAir air(20000ms);
	air.sequence->takeOffAir();
	air.watchOut();
	REQUIRE(air.out->plays());

	REQUIRE(air.sequence->putOnAir(air.captured.id()));
	CHECK(channelName() == "Tapeloop in");
	CHECK(air.out->stops() == 1);
	CHECK(air.out->stopped());
	CHECK(air.in->stops() == 1);
	CHECK(air.in->plays());
}

TEST_CASE_METHOD(ObsFixture, "a transition stops when another source takes the channel from it", "[obs][sequence][air]")
{
	StingerOnAir air(20000ms);
	const OBSSourceAutoRelease other =
		obs_source_create_private(tapeloop::test::kTestPatternId, "Another plugin", nullptr);
	REQUIRE(other);
	obs_set_output_source(kAirChannel, other);
	REQUIRE(runUntil([&] { return !air.sequence->air().onAir(); }));
	CHECK(air.in->stops() == 1);
	CHECK(air.in->stopped());
	obs_set_output_source(kAirChannel, nullptr);
}

TEST_CASE_METHOD(ObsFixture, "a transition stops with the sequence that ran it", "[obs][sequence][air]")
{
	StingerOnAir air(20000ms);
	air.sequence.reset();
	CHECK(air.in->stops() == 1);
	CHECK(air.in->stopped());
}

TEST_CASE_METHOD(ObsFixture, "a way back stops with the sequence that ran it", "[obs][sequence][air]")
{
	StingerOnAir air(20000ms);
	air.sequence->takeOffAir();
	air.watchOut();
	REQUIRE(air.out->plays());
	air.sequence.reset();
	CHECK(air.out->stops() == 1);
	CHECK(air.out->stopped());
}

TEST_CASE_METHOD(ObsFixture, "a transition that ran its length is not stopped again", "[obs][sequence][air]")
{
	StingerOnAir air(3000ms);
	REQUIRE(runUntil([&] { return air.in->stops() == 1; }));
	CHECK(air.sequence->state().phase() == AirPhase::Intro);
	CHECK(air.in->stopped());

	REQUIRE(runUntil([&] { return air.sequence->state().phase() == AirPhase::Source; }));
	CHECK(air.in->stops() == 1);
	air.sequence->takeOffAir();
	air.watchOut();
	CHECK(air.in->stops() == 1);
	REQUIRE(runUntil([&] { return !air.sequence->air().onAir(); }));
	CHECK(air.in->stops() == 1);
	CHECK(air.out->stops() == 1);
}

TEST_CASE_METHOD(ObsFixture, "a transition whose video never opens holds a replay back once, and briefly",
		 "[obs][sequence][air]")
{
	registerReplaySource({});
	registerFade();
	registerStinger();
	const UiTasks ui;
	Catalog catalog;
	catalog.stinger = R"({"media_ms": 2000, "open_after_ms": 600000})";
	ReplayLibrary library;
	ReplayStore store;
	std::optional<SequencePlayer> sequence(std::in_place, library, store);
	REQUIRE(sequence->player());
	sequence->setTransitions(&catalog);

	AirSettings air;
	air.into = {"Stinger", 100ms};
	setAir(*sequence, air);
	const Captured captured(library, {"a"}, 120);

	const auto timePutOnAir = [&] {
		const auto before = std::chrono::steady_clock::now();
		REQUIRE(sequence->putOnAir(captured.id()));
		return std::chrono::steady_clock::now() - before;
	};
	const auto comeOff = [&] {
		sequence->takeOffAir();
		REQUIRE(runUntil([&] { return !sequence->air().onAir(); }));
	};

	const tapeloop::test::LogCounter gaveUp("A transition is not ready yet");
	const auto first = timePutOnAir();
	CHECK(first < 1s);
	CHECK(gaveUp.lines == 1);
	CHECK(shownName() == "Tapeloop replay");
	// With no length to go by, it runs out at once as OBS's own does.
	CHECK(runUntil([] { return timeOnChannel() >= 1.0f; }));
	comeOff();

	// Counted and not timed: this video never opens, so a wait always says so, while a loaded
	// machine can stall a press that waits for nothing by as long as the wait.
	timePutOnAir();
	CHECK(gaveUp.lines == 1);
	comeOff();

	// One with no video at all has nothing to wait for.
	catalog.stinger = "{}";
	const auto noVideo = timePutOnAir();
	CHECK(noVideo < first);
	CHECK(shownName() == "Tapeloop replay");

	sequence.reset();
	obs_wait_for_destroy_queue();
}

TEST_CASE_METHOD(ObsFixture, "an intro whose file is missing is looked for again at the press and off air",
		 "[obs][sequence][air]")
{
	registerReplaySource({});
	const UiTasks ui;
	const TempDirectory folder;
	ReplayLibrary library;
	ReplayStore store;
	std::optional<SequencePlayer> sequence(std::in_place, library, store);
	REQUIRE(sequence->player());

	const std::filesystem::path path = folder.path() / "intro.png";
	AirSettings air;
	air.intro = {AirMediaKind::Image, path.string(), 500ms};
	setAir(*sequence, air);
	CHECK_FALSE(sequence->air().hasIntro());
	CHECK(sequence->air().missingIntro() == path.string());

	const Captured captured(library, {"a"}, 120);
	// One look for the settings, one for the press and one as the replay goes off air.
	uint64_t looks = 1;
	CHECK(store.readsDone() == looks);
	const auto looked = [&] {
		++looks;
		return runUntil([&] { return store.readsDone() == looks; });
	};
	const tapeloop::test::LogCounter without("so the replay goes on air without");
	REQUIRE(sequence->putOnAir(captured.id()));
	CHECK(sequence->state().phase() == AirPhase::Source);
	CHECK(without.lines == 1);
	REQUIRE(looked());
	sequence->takeOffAir();
	CHECK(sequence->state().phase() == AirPhase::Live);
	REQUIRE(looked());

	SECTION("back before a press, which finds it for the next one")
	{
		CHECK(fileIn(folder, "intro.png") == path.string());
		CHECK(sequence->air().missingIntro() == path.string());
		REQUIRE(sequence->putOnAir(captured.id()));
		CHECK(sequence->state().phase() == AirPhase::Source);
		REQUIRE(looked());
		sequence->takeOffAir();
	}
	SECTION("back while a replay is on air")
	{
		REQUIRE(sequence->putOnAir(captured.id()));
		REQUIRE(looked());
		CHECK(fileIn(folder, "intro.png") == path.string());
		sequence->takeOffAir();
	}
	SECTION("back as the settings are saved")
	{
		CHECK(fileIn(folder, "intro.png") == path.string());
		sequence->setAir(air);
	}
	REQUIRE(runUntil([&] { return sequence->air().hasIntro(); }));
	CHECK(sequence->air().missingIntro().empty());
	REQUIRE(sequence->putOnAir(captured.id()));
	CHECK(sequence->state().phase() == AirPhase::Intro);

	sequence.reset();
	obs_wait_for_destroy_queue();
}

TEST_CASE_METHOD(ObsFixture, "closing does not look for a missing intro and outro again", "[obs][sequence][air]")
{
	AirSetup setup;
	AirSettings air;
	air.intro = {AirMediaKind::Image, (setup.folder.path() / "intro.png").string(), 500ms};
	air.outro = {AirMediaKind::Video, (setup.folder.path() / "outro.mp4").string()};
	setAir(*setup.sequence, air);
	SECTION("off air")
	{
		CHECK(setup.store.readsDone() == 2);
	}
	SECTION("on air")
	{
		setup.putOnAir();
		REQUIRE(runUntil([&] { return setup.store.readsDone() == 4; }));
	}
	const uint64_t looks = setup.store.readsDone();
	setup.sequence->close();
	CHECK(setup.phase() == AirPhase::Live);
	// The store looks in order, so any look closing asked for is counted before this one.
	const auto after = setup.store.lookFor(setup.folder.path() / "any.png");
	REQUIRE(runUntil([&] { return after->done() && setup.store.readsDone() > looks; }));
	CHECK(setup.store.readsDone() == looks + 1);
}

TEST_CASE_METHOD(ObsFixture, "without OBS's fade, a replay cuts on air and off", "[obs][sequence][air]")
{
	registerReplaySource({});
	const UiTasks ui;
	ReplayLibrary library;
	ReplayStore store;
	std::optional<SequencePlayer> sequence(std::in_place, library, store);
	REQUIRE(sequence->player());

	const Captured captured(library, {"a"}, 120);
	REQUIRE(sequence->putOnAir(captured.id()));
	{
		const OBSSourceAutoRelease onChannel = obs_get_output_source(kAirChannel);
		CHECK(onChannel.Get() == sequence->source());
	}
	CHECK(playing(*sequence) == "a");
	const uint64_t onAir = sequence->player()->state().clip;
	sequence->takeOffAir();
	CHECK(sequence->state().phase() == AirPhase::Live);
	CHECK(channelName().empty());
	CHECK(cuedOn(*sequence, captured.id(), "a", onAir));
	CHECK(channelName().empty());

	sequence.reset();
	obs_wait_for_destroy_queue();
}

TEST_CASE_METHOD(ObsFixture, "a sequence lets go of what it made for air before OBS shuts down", "[obs][sequence][air]")
{
	registerReplaySource({});
	registerFade();
	const UiTasks ui;
	const TempDirectory folder;
	ReplayLibrary library;
	ReplayStore store;
	std::optional<SequencePlayer> sequence(std::in_place, library, store);
	REQUIRE(sequence->player());

	AirSettings air;
	air.intro = {AirMediaKind::Image, fileIn(folder, "intro.png"), 20000ms};
	air.outro = {AirMediaKind::Video, fileIn(folder, "outro.mp4")};
	setAir(*sequence, air);

	std::vector<OBSWeakSourceAutoRelease> made;
	made.emplace_back(obs_source_get_weak_source(sequence->air().partSource(AirPhase::Intro)));
	made.emplace_back(obs_source_get_weak_source(sequence->air().partSource(AirPhase::Outro)));
	const Captured captured(library, {"a"}, 120);
	REQUIRE(sequence->putOnAir(captured.id()));
	{
		const OBSSourceAutoRelease in = obs_get_output_source(kAirChannel);
		made.emplace_back(obs_source_get_weak_source(in));
	}
	sequence->takeOffAir();
	CHECK(sequence->state().phase() == AirPhase::Outro);
	sequence->takeOffAir();
	CHECK(sequence->air().leaving());
	{
		const OBSSourceAutoRelease out = obs_get_output_source(kAirChannel);
		made.emplace_back(obs_source_get_weak_source(out));
	}
	for (const OBSWeakSourceAutoRelease &weak : made) {
		REQUIRE(weak);
		CHECK_FALSE(obs_weak_source_expired(weak));
	}

	sequence->destroyAir();
	CHECK(sequence->state().phase() == AirPhase::Live);
	CHECK(channelName().empty());
	// The audio thread holds what it mixes until the end of its turn.
	for (const OBSWeakSourceAutoRelease &weak : made) {
		CHECK(waitFor([&] { return obs_weak_source_expired(weak); }, 2000ms));
	}
	REQUIRE(playerUntil(*sequence, [](const PlayerState &state) { return !state.loaded; }));
	CHECK_FALSE(sequence->putOnAir(captured.id()));
	sequence->open();
	CHECK(sequence->closed());
	CHECK_FALSE(sequence->putOnAir(captured.id()));

	sequence.reset();
	obs_wait_for_destroy_queue();
}

TEST_CASE_METHOD(ObsFixture, "a replay out of memory as OBS exits still lets go of what it made",
		 "[obs][sequence][air]")
{
	if (!tapeloop::test::kAllocationFailures) {
		SKIP("allocations cannot be made to fail in this build");
	}
	bool threwOnce = false;
	for (size_t skip = 0;; ++skip) {
		CAPTURE(skip);
		AirSetup setup;
		setup.putOnAir();
		// Waits for the replay to go off air, where looking for it can run out of memory.
		AirSettings air;
		air.intro = {AirMediaKind::Image, fileIn(setup.folder, "intro.png"), 20000ms};
		setup.sequence->setAir(air);

		bool threw = false;
		bool triggered = false;
		{
			const tapeloop::test::AllocationFailure failure(skip);
			try {
				setup.sequence->destroyAir();
			} catch (const std::bad_alloc &) {
				threw = true;
			}
			triggered = failure.triggered();
		}
		threwOnce = threwOnce || threw;
		CHECK(setup.sequence->air().partSource(AirPhase::Source) == nullptr);
		CHECK_FALSE(setup.sequence->air().onAir());
		CHECK(channelName().empty());
		if (!triggered) {
			break;
		}
	}
	CHECK(threwOnce);
}

TEST_CASE_METHOD(ObsFixture, "a video intro that never says it started gives way after the wait for it",
		 "[obs][sequence][air]")
{
	registerFade();
	AirSetup setup;
	AirSettings air;
	air.intro = {AirMediaKind::Video, fileIn(setup.folder, "intro.mp4")};
	setAir(*setup.sequence, air);
	obs_source_t *intro = setup.sequence->air().partSource(AirPhase::Intro);
	REQUIRE(intro);
	const OBSDataAutoRelease silent = obs_data_create();
	obs_data_set_bool(silent, "restart_on_activate", false);
	obs_data_set_int(silent, "duration_ms", 60000);
	obs_source_update(intro, silent);
	// The update waits for a tick, and until then the video would say it started.
	REQUIRE(runUntil([&] { return obs_source_media_get_duration(intro) == 60000; }));

	const auto start = std::chrono::steady_clock::now();
	setup.putOnAir();
	CHECK(holdsFor(4000ms, [&] { return setup.phase() == AirPhase::Intro; }));
	REQUIRE(runUntil([&] { return setup.phase() != AirPhase::Intro; }));
	CHECK(std::chrono::steady_clock::now() - start < 8s);
	CHECK(setup.phase() == AirPhase::Source);
}

// A replay with a video intro, which the media source can or cannot play.
struct IntroFileSetup : AirSetup {
	explicit IntroFileSetup(bool playable)
	{
		air.intro = {AirMediaKind::Video,
			     playable ? fileIn(folder, "intro.mp4") : unplayableFileIn(folder, "intro.mp4")};
		air.back.duration = 100ms;
		setAir(*sequence, air);
		REQUIRE(sequence->air().hasIntro());
	}

	obs_source_t *intro() const { return sequence->air().partSource(AirPhase::Intro); }
	std::string unplayable() const { return sequence->air().unplayableIntro(); }

	// Has the intro say it ended until the replay follows it: an end before it started
	// counts for nothing.
	void endIntro()
	{
		REQUIRE(phase() == AirPhase::Intro);
		REQUIRE(runUntil([&] {
			if (phase() == AirPhase::Intro) {
				obs_source_media_ended(intro());
			}
			return phase() == AirPhase::Source;
		}));
	}

	void goLive()
	{
		sequence->takeOffAir();
		REQUIRE(runUntil([&] { return !sequence->air().onAir(); }));
	}

	AirSettings air;
	const tapeloop::test::LogCounter logged{"could not be played"};
};

TEST_CASE_METHOD(ObsFixture, "a video intro that could not be played is told of until it plays", "[obs][sequence][air]")
{
	registerFade();
	IntroFileSetup setup(false);
	const std::string path = setup.air.intro.path;
	CHECK(setup.unplayable().empty());
	setup.putOnAir();
	// Known as it was made, so the replay goes on air as with no intro.
	CHECK(setup.phase() == AirPhase::Source);
	CHECK(channelName() == "Tapeloop in");
	CHECK(shownName() == "Tapeloop replay");
	CHECK(setup.unplayable() == path);
	CHECK(setup.logged.lines == 1);
	// It is there, and the outro is another matter.
	CHECK(setup.sequence->air().missingIntro().empty());
	CHECK(setup.sequence->air().unplayableOutro().empty());
	// Looked for with the settings and at the press, and again as the replay goes off air.
	REQUIRE(runUntil([&] { return setup.store.readsDone() == 2; }));
	setup.goLive();
	CHECK(setup.unplayable() == path);

	SECTION("again at the next replay, with a line of its own in the log")
	{
		setup.putOnAir();
		CHECK(setup.phase() == AirPhase::Source);
		CHECK(setup.unplayable() == path);
		CHECK(setup.logged.lines == 2);
	}
	SECTION("mended, and played out at the next replay")
	{
		CHECK(fileIn(setup.folder, "intro.mp4") == path);
		setup.putOnAir();
		CHECK(setup.unplayable() == path);
		setup.endIntro();
		CHECK(setup.unplayable().empty());
		CHECK(setup.logged.lines == 1);
	}
	SECTION("mended, and cut short at the next replay")
	{
		CHECK(fileIn(setup.folder, "intro.mp4") == path);
		setup.putOnAir();
		setup.goLive();
		CHECK(setup.unplayable().empty());
		CHECK(setup.logged.lines == 1);
	}
	SECTION("deleted, after which replays go on air without it")
	{
		REQUIRE(runUntil([&] { return setup.store.readsDone() == 3; }));
		CHECK(std::filesystem::remove(path));
		// The settings, saved as they were, have it looked for at once.
		setAir(*setup.sequence, setup.air);
		REQUIRE(runUntil([&] { return setup.sequence->air().missingIntro() == path; }));
		CHECK(setup.unplayable().empty());
		CHECK_FALSE(setup.sequence->air().hasIntro());
		setup.putOnAir();
		CHECK(setup.phase() == AirPhase::Source);
		CHECK(setup.logged.lines == 1);
	}
	SECTION("deleted, and found missing as the next replay goes off air")
	{
		REQUIRE(runUntil([&] { return setup.store.readsDone() == 3; }));
		CHECK(std::filesystem::remove(path));
		setup.putOnAir();
		REQUIRE(runUntil([&] { return setup.store.readsDone() == 4; }));
		setup.goLive();
		CHECK(runUntil([&] { return setup.sequence->air().missingIntro() == path; }));
		CHECK(setup.unplayable().empty());
	}
	SECTION("until another one is picked")
	{
		setup.air.intro.path = fileIn(setup.folder, "other.mp4");
		setAir(*setup.sequence, setup.air);
		CHECK(setup.unplayable().empty());
	}
	SECTION("until none is")
	{
		setup.air.intro = {};
		setAir(*setup.sequence, setup.air);
		CHECK(setup.unplayable().empty());
	}
	SECTION("until OBS exits")
	{
		setup.sequence->destroyAir();
		CHECK(setup.unplayable().empty());
	}
}

TEST_CASE_METHOD(ObsFixture, "a video intro that opened too late is kept for the next replay", "[obs][sequence][air]")
{
	registerFade();
	IntroFileSetup setup(true);
	openAfter(setup.intro(), 600000);
	const auto start = std::chrono::steady_clock::now();
	setup.putOnAir();
	// OBS's source says nothing while it opens its file, so its five seconds have to run out.
	REQUIRE(runUntil([&] { return setup.phase() == AirPhase::Source; }));
	CHECK(std::chrono::steady_clock::now() - start >= 4900ms);
	CHECK(setup.unplayable() == setup.air.intro.path);
	setup.goLive();
	// Held, so that another source cannot be given its address.
	const OBSSourceAutoRelease first = obs_source_get_ref(setup.intro());

	SECTION("open by then")
	{
		openAfter(first, 0);
		REQUIRE(runUntil([&] { return obs_source_media_get_time(first) > 0; }));
		// Taken off air as it opened, OBS's source says it ended.
		obs_source_media_ended(first);
		setup.putOnAir();
		CHECK(setup.intro() == first);
	}
	SECTION("still opening then, and open before its time is over")
	{
		setup.putOnAir();
		CHECK(setup.intro() == first);
		CHECK(setup.unplayable() == setup.air.intro.path);
		openAfter(first, 0);
	}
	setup.endIntro();
	CHECK(setup.unplayable().empty());
	CHECK(setup.logged.lines == 1);
}

TEST_CASE_METHOD(ObsFixture, "a video intro that failed as it was made is made again at each press",
		 "[obs][sequence][air]")
{
	registerFade();
	IntroFileSetup setup(false);
	const OBSSourceAutoRelease first = obs_source_get_ref(setup.intro());
	SECTION("the file still broken")
	{
		setup.putOnAir();
		CHECK(setup.intro() != first);
		CHECK(setup.phase() == AirPhase::Source);
		CHECK(setup.unplayable() == setup.air.intro.path);
		setup.goLive();
		const OBSSourceAutoRelease second = obs_source_get_ref(setup.intro());
		setup.putOnAir();
		CHECK(setup.intro() != second);
		CHECK(setup.phase() == AirPhase::Source);
	}
	SECTION("the file mended before the first replay")
	{
		CHECK(fileIn(setup.folder, "intro.mp4") == setup.air.intro.path);
		setup.putOnAir();
		CHECK(setup.intro() != first);
		setup.endIntro();
		CHECK(setup.unplayable().empty());
		CHECK(setup.logged.lines == 0);
	}
}

TEST_CASE_METHOD(ObsFixture, "a video intro that ended with nothing decoded is made again for the next replay",
		 "[obs][sequence][air]")
{
	registerFade();
	IntroFileSetup setup(true);
	openAfter(setup.intro(), 600000);
	setup.putOnAir();
	setup.endIntro();
	CHECK(setup.unplayable() == setup.air.intro.path);
	setup.goLive();
	const OBSSourceAutoRelease first = obs_source_get_ref(setup.intro());
	setup.putOnAir();
	CHECK(setup.intro() != first);
}

TEST_CASE_METHOD(ObsFixture, "a video intro of sound alone is told of until a picture is shown", "[obs][sequence][air]")
{
	registerFade();
	IntroFileSetup setup(true);
	setup.air.intro.path = (setup.folder.path() / "sound.mp4").string();
	std::ofstream(setup.air.intro.path) << tapeloop::test::kSoundOnlyFile;
	setAir(*setup.sequence, setup.air);
	REQUIRE(setup.sequence->air().hasIntro());
	setup.putOnAir();
	REQUIRE(obs_source_media_get_time(setup.intro()) > 0);
	setup.endIntro();
	CHECK(setup.unplayable() == setup.air.intro.path);
	CHECK(setup.logged.lines == 1);
	setup.goLive();

	SECTION("again at the next replay")
	{
		setup.putOnAir();
		setup.endIntro();
		CHECK(setup.unplayable() == setup.air.intro.path);
		CHECK(setup.logged.lines == 2);
	}
	SECTION("mended, and played out at the next replay")
	{
		CHECK(fileIn(setup.folder, "sound.mp4") == setup.air.intro.path);
		setup.putOnAir();
		setup.endIntro();
		CHECK(setup.unplayable().empty());
		CHECK(setup.logged.lines == 1);
	}
}

TEST_CASE_METHOD(ObsFixture, "a video intro whose length is known but shows nothing is told of once it is over",
		 "[obs][sequence][air]")
{
	registerFade();
	IntroFileSetup setup(true);
	setup.air.intro.path = (setup.folder.path() / "sound.mp4").string();
	std::ofstream(setup.air.intro.path) << tapeloop::test::kSoundOnlyFile;
	setAir(*setup.sequence, setup.air);
	setLength(setup.intro(), 1);
	REQUIRE(runUntil([&] { return obs_source_media_get_duration(setup.intro()) == 1; }));
	setup.putOnAir();
	REQUIRE(runUntil([&] { return setup.phase() == AirPhase::Source; }));
	CHECK(setup.unplayable() == setup.air.intro.path);
	CHECK(setup.logged.lines == 1);
}

TEST_CASE_METHOD(ObsFixture, "a video intro cut short is not said to be unplayable", "[obs][sequence][air]")
{
	registerFade();
	IntroFileSetup setup(true);
	openAfter(setup.intro(), 600000);
	const SignalCount started(setup.intro(), "media_started");
	setup.putOnAir();

	SECTION("skipped before it started")
	{
		setup.sequence->skip();
		CHECK(setup.phase() == AirPhase::Source);
	}
	SECTION("skipped")
	{
		REQUIRE(runUntil([&] { return started.value() == 1; }));
		setup.sequence->skip();
		CHECK(setup.phase() == AirPhase::Source);
	}
	SECTION("skipped as it ended, before the UI thread heard of it")
	{
		REQUIRE(runUntil([&] { return started.value() == 1; }));
		obs_source_media_ended(setup.intro());
		REQUIRE(tapeloop::test::waitFor([] { return UiTasks::pending() > 0; }, std::chrono::seconds(5)));
		setup.sequence->skip();
	}
	SECTION("taken off air")
	{
		REQUIRE(runUntil([&] { return started.value() == 1; }));
		setup.sequence->takeOffAir();
	}
	SECTION("off air as another source takes the channel")
	{
		REQUIRE(runUntil([&] { return started.value() == 1; }));
		const OBSSourceAutoRelease other = createTestPattern(320, 180, "other");
		obs_set_output_source(kAirChannel, other);
		REQUIRE(runUntil([&] { return !setup.sequence->air().onAir(); }));
		obs_set_output_source(kAirChannel, nullptr);
	}
	SECTION("closed as the scene collection changes")
	{
		REQUIRE(runUntil([&] { return started.value() == 1; }));
		setup.sequence->close();
	}
	// OBS's source says it ended from a thread of its own, which may come late.
	obs_source_media_ended(setup.intro());
	CHECK(holdsFor(500ms, [&] { return setup.unplayable().empty(); }));
	CHECK(setup.logged.lines == 0);
}

TEST_CASE_METHOD(ObsFixture, "a video intro that ended at once is not said to be unplayable", "[obs][sequence][air]")
{
	registerFade();
	IntroFileSetup setup(true);
	setup.putOnAir();
	setup.endIntro();
	CHECK(setup.unplayable().empty());
	CHECK(setup.logged.lines == 0);
}

TEST_CASE_METHOD(ObsFixture, "a video intro OBS gave up on is left out by a press during a way back",
		 "[obs][sequence][air]")
{
	registerFade();
	IntroFileSetup setup(true);
	setup.air.back.duration = 20000ms;
	setAir(*setup.sequence, setup.air);
	openAfter(setup.intro(), 600000);
	const OBSSourceAutoRelease first = obs_source_get_ref(setup.intro());
	setup.putOnAir();
	setup.endIntro();
	CHECK(setup.logged.lines == 1);
	setup.sequence->takeOffAir();
	REQUIRE(setup.leaving());

	// It is not made again while something is on air.
	setup.putOnAir();
	CHECK(setup.intro() == first);
	CHECK(setup.phase() == AirPhase::Source);
	CHECK(channelName() == "Tapeloop in");
	CHECK(shownName() == "Tapeloop replay");
	CHECK(setup.unplayable() == setup.air.intro.path);
	CHECK(setup.logged.lines == 2);
}

TEST_CASE_METHOD(ObsFixture, "an image intro is never said to be unplayable", "[obs][sequence][air]")
{
	registerFade();
	AirSetup setup;
	AirSettings air;
	air.intro = {AirMediaKind::Image, unplayableFileIn(setup.folder, "intro.png"), 500ms};
	setAir(*setup.sequence, air);
	const tapeloop::test::LogCounter logged("could not be played");
	setup.putOnAir();
	CHECK(setup.phase() == AirPhase::Intro);
	REQUIRE(runUntil([&] { return setup.phase() == AirPhase::Source; }));
	CHECK(setup.sequence->air().unplayableIntro().empty());
	CHECK(logged.lines == 0);
}

TEST_CASE_METHOD(ObsFixture, "a video intro that says it started again keeps to its first start",
		 "[obs][sequence][air]")
{
	registerFade();
	AirSetup setup;
	AirSettings air;
	air.intro = {AirMediaKind::Video, fileIn(setup.folder, "intro.mp4")};
	setAir(*setup.sequence, air);
	obs_source_t *intro = setup.sequence->air().partSource(AirPhase::Intro);
	REQUIRE(intro);
	setLength(intro, 300);

	setup.putOnAir();
	// Its end never comes, so its length and the slack after it, counted from the first start,
	// end it within this.
	const auto giveUp = std::chrono::steady_clock::now() + 6s;
	while (setup.phase() == AirPhase::Intro && std::chrono::steady_clock::now() < giveUp) {
		obs_source_media_started(intro);
		UiTasks::run();
		std::this_thread::sleep_for(20ms);
	}
	CHECK(setup.phase() == AirPhase::Source);
}

TEST_CASE_METHOD(ObsFixture, "a video intro is made to play once from the start and stay open", "[obs][sequence][air]")
{
	AirSetup setup;
	AirSettings air;
	air.intro = {AirMediaKind::Video, fileIn(setup.folder, "intro.mp4")};
	setAir(*setup.sequence, air);
	REQUIRE(setup.sequence->air().partSource(AirPhase::Intro));

	// OBS's media source has its own defaults, which these must not be left to. What it does
	// with them is not shown here, as the harness does not load it.
	const OBSDataAutoRelease settings = obs_source_get_settings(setup.sequence->air().partSource(AirPhase::Intro));
	const auto says = [&](const char *name, bool value) {
		return obs_data_has_user_value(settings, name) && obs_data_get_bool(settings, name) == value;
	};
	CHECK(says("is_local_file", true));
	CHECK(std::string(obs_data_get_string(settings, "local_file")) == air.intro.path);
	CHECK(says("looping", false));
	CHECK(says("restart_on_activate", true));
	CHECK(says("clear_on_media_end", false));
	CHECK(says("close_when_inactive", false));
}

TEST_CASE_METHOD(AsyncMediaFixture, "a video intro plays from its start each time a replay goes on air",
		 "[obs][sequence][air]")
{
	registerFade();
	AirSetup setup;
	AirSettings air;
	air.intro = {AirMediaKind::Video, fileIn(setup.folder, "intro.mp4")};
	air.into.duration = 100ms;
	air.back.duration = 100ms;
	setAir(*setup.sequence, air);
	obs_source_t *source = setup.sequence->air().partSource(AirPhase::Intro);
	REQUIRE(source);
	AsyncMedia &intro = AsyncMedia::of(source);
	// Kept open and still while nothing is on air.
	waitForPasses(2);
	CHECK(intro.starts() == 0);

	for (int replay = 1; replay <= 2; ++replay) {
		CAPTURE(replay);
		setup.putOnAir();
		REQUIRE(runUntil([&] { return intro.starts() == replay; }));
		CHECK(obs_source_get_width(source) == 0);
		REQUIRE(intro.give(0xff0000ff));
		CHECK(runUntil([&] { return obs_source_get_width(source) != 0; }));
		CHECK(setup.phase() == AirPhase::Intro);
		REQUIRE(intro.finish());
		REQUIRE(runUntil([&] { return setup.phase() == AirPhase::Source; }));
		setup.sequence->takeOffAir();
		REQUIRE(runUntil([&] { return !setup.sequence->air().onAir(); }));
		waitForPasses(2);
		CHECK(intro.starts() == replay);
	}
}

TEST_CASE_METHOD(AsyncMediaFixture, "an intro of sound alone gives way as its sound ends", "[obs][sequence][air]")
{
	registerFade();
	AirSetup setup;
	AirSettings air;
	air.intro = {AirMediaKind::Video, fileIn(setup.folder, "intro.mp3")};
	setAir(*setup.sequence, air);
	obs_source_t *source = setup.sequence->air().partSource(AirPhase::Intro);
	REQUIRE(source);
	AsyncMedia &intro = AsyncMedia::of(source);
	setup.putOnAir();
	REQUIRE(runUntil([&] { return intro.starts() == 1; }));
	waitForPasses(2);
	CHECK(setup.phase() == AirPhase::Intro);

	Passes passes;
	REQUIRE(intro.finish());
	for (int i = 0; i < 3; ++i) {
		passes.next([] {});
		UiTasks::run();
	}
	CHECK(setup.phase() == AirPhase::Source);
}

TEST_CASE_METHOD(ObsFixture, "a replay closed just after another source took its channel leaves that source there",
		 "[obs][sequence][air]")
{
	registerFade();
	AirSetup setup;
	setup.putOnAir();
	const OBSSourceAutoRelease other =
		obs_source_create_private(tapeloop::test::kTestPatternId, "Another plugin", nullptr);
	REQUIRE(other);
	obs_set_output_source(kAirChannel, other);

	// Before the UI thread hears of it.
	setup.sequence->close();
	CHECK(setup.phase() == AirPhase::Live);
	CHECK(channelName() == "Another plugin");
	obs_set_output_source(kAirChannel, nullptr);
}

TEST_CASE_METHOD(ObsFixture, "a replay cut off air just after another source took its channel leaves that source there",
		 "[obs][sequence][air]")
{
	AirSetup setup;
	setup.putOnAir();
	const OBSSourceAutoRelease other =
		obs_source_create_private(tapeloop::test::kTestPatternId, "Another plugin", nullptr);
	REQUIRE(other);
	obs_set_output_source(kAirChannel, other);

	// Before the UI thread hears of it.
	setup.sequence->takeOffAir();
	CHECK(setup.phase() == AirPhase::Live);
	CHECK(channelName() == "Another plugin");
	obs_set_output_source(kAirChannel, nullptr);
}

// Another plugin writes the channel, and the UI thread acts on the replay before the task
// that would tell it runs.
TEST_CASE_METHOD(ObsFixture,
		 "a replay faded off air just after another source took its channel leaves that source there",
		 "[obs][sequence][air]")
{
	registerFade();
	AirSetup setup;
	setup.putOnAir();
	CHECK(playing(*setup.sequence) == "a");
	const uint64_t onAir = setup.sequence->player()->state().clip;
	const tapeloop::test::LogCounter said("Another source took the replay's channel");
	const OBSSourceAutoRelease other =
		obs_source_create_private(tapeloop::test::kTestPatternId, "Another plugin", nullptr);
	REQUIRE(other);
	obs_set_output_source(kAirChannel, other);
	REQUIRE(waitFor([] { return UiTasks::pending() > 0; }, 5000ms));

	setup.sequence->takeOffAir();
	CHECK(setup.phase() == AirPhase::Live);
	CHECK_FALSE(setup.leaving());
	CHECK_FALSE(setup.sequence->air().onAir());
	CHECK(channelName() == "Another plugin");
	CHECK(cuedOn(*setup.sequence, setup.captured.id(), "a", onAir));
	CHECK(holdsFor(100ms, [] { return channelName() == "Another plugin"; }));
	// The task that was waiting finds nothing left to do.
	CHECK(said.lines == 1);
	obs_set_output_source(kAirChannel, nullptr);
}

TEST_CASE_METHOD(ObsFixture, "an outro just after another source took the channel leaves that source there",
		 "[obs][sequence][air]")
{
	AirSetup setup;
	AirSettings air;
	air.outro = {AirMediaKind::Image, fileIn(setup.folder, "outro.png"), 20000ms};
	setAir(*setup.sequence, air);
	setup.putOnAir();
	CHECK(playing(*setup.sequence) == "a");
	const uint64_t onAir = setup.sequence->player()->state().clip;
	const OBSSourceAutoRelease other =
		obs_source_create_private(tapeloop::test::kTestPatternId, "Another plugin", nullptr);
	REQUIRE(other);
	obs_set_output_source(kAirChannel, other);
	REQUIRE(waitFor([] { return UiTasks::pending() > 0; }, 5000ms));

	setup.sequence->takeOffAir();
	CHECK(setup.phase() == AirPhase::Live);
	CHECK_FALSE(setup.sequence->air().onAir());
	CHECK(channelName() == "Another plugin");
	CHECK(cuedOn(*setup.sequence, setup.captured.id(), "a", onAir));
	CHECK(holdsFor(100ms, [] { return channelName() == "Another plugin"; }));
	obs_set_output_source(kAirChannel, nullptr);
}

TEST_CASE_METHOD(ObsFixture, "a skip by a cut just after another source took the channel leaves that source there",
		 "[obs][sequence][air]")
{
	AirSetup setup;
	AirSettings air;
	air.intro = {AirMediaKind::Image, fileIn(setup.folder, "intro.png"), 20000ms};
	setAir(*setup.sequence, air);
	setup.putOnAir();
	REQUIRE(setup.phase() == AirPhase::Intro);
	const OBSSourceAutoRelease other =
		obs_source_create_private(tapeloop::test::kTestPatternId, "Another plugin", nullptr);
	REQUIRE(other);
	obs_set_output_source(kAirChannel, other);
	REQUIRE(waitFor([] { return UiTasks::pending() > 0; }, 5000ms));

	setup.sequence->skip();
	CHECK(setup.phase() == AirPhase::Live);
	CHECK_FALSE(setup.sequence->air().onAir());
	CHECK(channelName() == "Another plugin");
	CHECK(cuedOn(*setup.sequence, setup.captured.id(), "a"));
	CHECK(holdsFor(100ms, [] { return channelName() == "Another plugin"; }));
	obs_set_output_source(kAirChannel, nullptr);
}

TEST_CASE_METHOD(ObsFixture, "a skip by a cut just after another plugin emptied the channel leaves it empty",
		 "[obs][sequence][air]")
{
	AirSetup setup;
	AirSettings air;
	air.intro = {AirMediaKind::Image, fileIn(setup.folder, "intro.png"), 20000ms};
	setAir(*setup.sequence, air);
	setup.putOnAir();
	REQUIRE(setup.phase() == AirPhase::Intro);
	obs_set_output_source(kAirChannel, nullptr);

	setup.sequence->skip();
	CHECK(setup.phase() == AirPhase::Live);
	CHECK_FALSE(setup.sequence->air().onAir());
	CHECK(channelName().empty());
}

TEST_CASE_METHOD(ObsFixture, "a first part leaves a source that took the channel there", "[obs][sequence][air]")
{
	// Put on air checks the channel and loads the replay before its first part, a gap the
	// sequence offers no way into, so the composition is driven on its own here.
	struct Listener final : AirListener {
		void outroShown() override {}
		void partEnded() override {}
		void wentOffAir() override { ++off; }
		int off = 0;
	};
	const UiTasks ui;
	const OBSSourceAutoRelease replay =
		obs_source_create_private(tapeloop::test::kTestPatternId, "A replay", nullptr);
	const OBSSourceAutoRelease other =
		obs_source_create_private(tapeloop::test::kTestPatternId, "Another plugin", nullptr);
	REQUIRE(replay);
	REQUIRE(other);
	Listener listener;
	ReplayStore store;
	AirComposition air(replay, store, listener);

	obs_set_output_source(kAirChannel, other);
	air.show(AirPhase::Source);
	CHECK(listener.off == 1);
	CHECK_FALSE(air.onAir());
	CHECK(channelName() == "Another plugin");

	obs_set_output_source(kAirChannel, nullptr);
	air.show(AirPhase::Source);
	CHECK(listener.off == 1);
	CHECK(air.onAir());
	CHECK(channelName() == "A replay");
}

TEST_CASE_METHOD(ObsFixture, "a channel given back before the UI thread looks keeps the replay on air",
		 "[obs][sequence][air]")
{
	registerFade();
	AirSetup setup;
	setup.putOnAir();
	{
		const OBSSourceAutoRelease ours = obs_get_output_source(kAirChannel);
		const OBSSourceAutoRelease other =
			obs_source_create_private(tapeloop::test::kTestPatternId, "Another plugin", nullptr);
		REQUIRE(other);
		obs_set_output_source(kAirChannel, other);
		obs_set_output_source(kAirChannel, ours);
	}

	REQUIRE(waitFor([] { return UiTasks::pending() > 0; }, 5000ms));
	CHECK(holdsFor(100ms, [&] { return setup.phase() == AirPhase::Source && setup.sequence->air().onAir(); }));
	CHECK(channelName() == "Tapeloop in");
}

TEST_CASE_METHOD(ObsFixture, "the end of a part skipped before the UI thread heard of it counts for nothing",
		 "[obs][sequence][air]")
{
	registerFade();
	AirSetup setup;
	AirSettings air;
	air.intro = {AirMediaKind::Image, fileIn(setup.folder, "intro.png"), 100ms};
	setAir(*setup.sequence, air);
	setup.putOnAir();

	REQUIRE(waitFor([] { return UiTasks::pending() > 0; }, 5000ms));
	setup.sequence->skip();
	CHECK(setup.phase() == AirPhase::Source);
	CHECK(holdsFor(300ms, [&] { return setup.phase() == AirPhase::Source; }));
}

TEST_CASE_METHOD(ObsFixture,
		 "the end of an outro cut short before the UI thread heard of it leaves the way back running",
		 "[obs][sequence][air]")
{
	registerFade();
	AirSetup setup;
	AirSettings air;
	air.outro = {AirMediaKind::Image, fileIn(setup.folder, "outro.png"), 100ms};
	air.back = {"", 20000ms};
	setAir(*setup.sequence, air);
	setup.putOnAir();
	setup.sequence->takeOffAir();
	REQUIRE(setup.phase() == AirPhase::Outro);

	REQUIRE(waitFor([] { return UiTasks::pending() > 0; }, 5000ms));
	setup.sequence->takeOffAir();
	CHECK(setup.leaving());
	CHECK(holdsFor(300ms, [&] { return setup.leaving(); }));
}

TEST_CASE_METHOD(ObsFixture, "a part on air stays active as the way back takes over from it", "[obs][sequence][air]")
{
	registerFade();
	AirSetup setup;
	setup.putOnAir();
	REQUIRE(obs_source_active(setup.sequence->source()));

	const ActiveAtChange watched(setup.sequence->source());
	setup.sequence->takeOffAir();
	REQUIRE(setup.leaving());
	CHECK(watched.changes() == 1);
	CHECK(watched.active());
}

TEST_CASE_METHOD(ObsFixture, "a replay's transitions fit the parts to the canvas", "[obs][sequence][air]")
{
	registerFade();
	AirSetup setup;
	AirSettings air;
	air.back = {"", 20000ms};
	setAir(*setup.sequence, air);

	setup.putOnAir();
	CHECK(channelName() == "Tapeloop in");
	checkTransitionOnChannelFits();

	setup.sequence->takeOffAir();
	REQUIRE(setup.leaving());
	CHECK(channelName() == "Tapeloop out");
	checkTransitionOnChannelFits();
}

TEST_CASE_METHOD(ObsFixture, "a way back that ran out lets go of the replay's last frame", "[obs][sequence][air]")
{
	registerFade();
	AirSetup setup;
	AirSettings air;
	air.back = {"", 100ms};
	setAir(*setup.sequence, air);
	setup.putOnAir();
	CHECK(playing(*setup.sequence) == "a");
	const uint64_t onAir = setup.sequence->player()->state().clip;
	const uint64_t id = setup.captured.id();
	CHECK(setup.sequence->replayPlaying() == id);
	bool current = true;
	SECTION("for the current replay, cued anew") {}
	SECTION("with no current replay")
	{
		REQUIRE(setup.library.remove(id));
		current = false;
	}

	setup.sequence->takeOffAir();
	REQUIRE(setup.leaving());
	// Nothing is cued while the way back shows the last frame.
	CHECK(setup.sequence->cuedReplay() == 0);
	CHECK(setup.sequence->replayPlaying() == id);
	REQUIRE(runUntil([&] { return !setup.sequence->air().onAir(); }));
	if (current) {
		CHECK(cuedOn(*setup.sequence, id, "a", onAir));
		CHECK(setup.sequence->replayPlaying() == id);
	} else {
		CHECK(setup.sequence->cuedReplay() == 0);
		CHECK(setup.sequence->replayPlaying() == 0);
		CHECK(playerUntil(*setup.sequence, [](const PlayerState &state) { return !state.loaded; }));
	}
}

TEST_CASE_METHOD(ObsFixture, "a replay closed during a way back lets go of its last frame", "[obs][sequence][air]")
{
	registerFade();
	AirSetup setup;
	AirSettings air;
	air.back = {"", 20000ms};
	setAir(*setup.sequence, air);
	setup.putOnAir();
	CHECK(playing(*setup.sequence) == "a");

	setup.sequence->takeOffAir();
	REQUIRE(setup.leaving());
	CHECK(setup.sequence->player()->state().loaded);
	CHECK(setup.sequence->replayPlaying() == setup.captured.id());

	setup.sequence->close();
	CHECK_FALSE(setup.sequence->air().onAir());
	CHECK(setup.sequence->replayPlaying() == 0);
	CHECK(playerUntil(*setup.sequence, [](const PlayerState &state) { return !state.loaded; }));
}

TEST_CASE_METHOD(ObsFixture, "a scrub let go of during a way back ends", "[obs][sequence][air]")
{
	registerFade();
	AirSetup setup;
	AirSettings air;
	air.back = {"", 20000ms};
	setup.sequence->setAir(air);
	setup.putOnAir();
	CHECK(playing(*setup.sequence) == "a");
	runScrub(ScrubHolder::Hotkeys, ScrubDirection::Backward, true, *setup.sequence);
	REQUIRE(playerUntil(*setup.sequence, [](const PlayerState &state) { return state.scrubbing; }));

	setup.sequence->takeOffAir();
	REQUIRE(setup.leaving());
	// The controls act on nothing now, but the replay's clip is still there, scrubbing.
	CHECK_FALSE(controlledPlayer(*setup.sequence));
	CHECK(setup.sequence->player()->state().scrubbing);
	runScrub(ScrubHolder::Hotkeys, ScrubDirection::Backward, false, *setup.sequence);
	CHECK(playerUntil(*setup.sequence, [](const PlayerState &state) { return !state.scrubbing; }));
	CHECK(setup.leaving());
}

TEST_CASE_METHOD(ObsFixture, "a replay on air changes nothing in OBS's lists", "[obs][sequence][air]")
{
	registerFade();
	const OBSSceneAutoRelease scene = obs_scene_create("Match");
	REQUIRE(scene);
	const OBSSourceAutoRelease camera =
		obs_source_create(tapeloop::test::kTestPatternId, "Camera", nullptr, nullptr);
	REQUIRE(camera);
	REQUIRE(obs_scene_add(scene, camera));
	obs_set_output_source(0, obs_scene_get_source(scene));

	const std::vector<std::string> before = listsOfObs();
	const std::vector<std::string> expected = {"input Camera",  "item Match Camera", "program Match",
						   "public Camera", "public Match",      "scene Match"};
	CHECK(before == expected);
	{
		AirSetup setup;
		AirSettings air;
		air.intro = {AirMediaKind::Image, fileIn(setup.folder, "intro.png"), 20000ms};
		air.outro = {AirMediaKind::Video, fileIn(setup.folder, "outro.mp4")};
		air.back = {"", 20000ms};
		setAir(*setup.sequence, air);
		CHECK(listsOfObs() == before);

		setup.putOnAir();
		CHECK(setup.phase() == AirPhase::Intro);
		CHECK(listsOfObs() == before);

		setup.sequence->skip();
		CHECK(setup.phase() == AirPhase::Source);
		CHECK(listsOfObs() == before);

		setup.sequence->takeOffAir();
		CHECK(setup.phase() == AirPhase::Outro);
		CHECK(listsOfObs() == before);

		setup.sequence->takeOffAir();
		CHECK(setup.leaving());
		CHECK(listsOfObs() == before);

		setup.sequence->close();
		CHECK_FALSE(setup.sequence->air().onAir());
		CHECK(listsOfObs() == before);
	}
	CHECK(listsOfObs() == before);

	obs_set_output_source(0, nullptr);
	// The main canvas keeps its scenes until they are removed, as the frontend does before
	// shutting down.
	obs_source_remove(obs_scene_get_source(scene));
}

TEST_CASE_METHOD(ObsFixture, "a collection changing cuts a replay on air and keeps the next one off",
		 "[obs][sequence][air]")
{
	registerFade();
	EventSetup setup;
	setup.answer(AirEvent::CollectionChanging);
	setup.checkCut();
	CHECK(setup.sequence->closed());
	CHECK(setup.sequence->state().sequence().entries().empty());
	CHECK_FALSE(setup.sequence->putOnAir(setup.captured.id()));
}

TEST_CASE_METHOD(ObsFixture, "scripting shutting down cuts a replay on air and keeps the next one off",
		 "[obs][sequence][air]")
{
	registerFade();
	EventSetup setup;
	setup.answer(AirEvent::ScriptingShutdown);
	setup.checkCut();
	CHECK(setup.sequence->closed());
	CHECK_FALSE(setup.sequence->putOnAir(setup.captured.id()));
}

TEST_CASE_METHOD(ObsFixture, "a collection's cleanup cuts a replay on air and starts from what it leaves",
		 "[obs][sequence][air]")
{
	registerFade();
	EventSetup setup;
	setup.answer(AirEvent::CollectionCleanup);
	setup.checkCut();
	CHECK(setup.sequence->closed());
	CHECK(setup.manager.settings().sources.empty());
	CHECK_FALSE(setup.sequence->air().hasOutro());
}

TEST_CASE_METHOD(ObsFixture, "a collection change in the order OBS sends it leaves the next replay ready",
		 "[obs][sequence][air]")
{
	registerFade();
	EventSetup setup;
	setup.answer(AirEvent::CollectionChanging);
	setup.checkCut();
	setup.answer(AirEvent::CollectionCleanup);
	setup.checkCut();
	REQUIRE(setup.sequence->closed());

	setup.answer(AirEvent::CollectionChanged);
	CHECK_FALSE(setup.sequence->closed());
	CHECK(setup.sequence->putOnAir(setup.captured.id()));
	CHECK(setup.phase() == AirPhase::Source);
}

TEST_CASE_METHOD(ObsFixture, "a collection counts as opened once its settings are in place", "[obs][sequence][dock]")
{
	registerFade();
	EventSetup setup;
	const tapeloop::obs::ManagerDockBackend dock(setup.manager, &*setup.sequence);
	OBSDataAutoRelease collection = obs_data_create();
	setup.settings.playerPlace = tapeloop::PlayerPlace::Window;
	setup.manager.setSettings(setup.settings);
	setup.manager.save(collection);
	const uint64_t opened = dock.collectionsOpened();

	setup.answer(AirEvent::CollectionChanging);
	setup.answer(AirEvent::CollectionCleanup);
	CHECK(dock.settings().playerPlace == tapeloop::PlayerPlace::Dock);
	CHECK(dock.collectionsOpened() == opened);
	setup.manager.load(collection);
	CHECK(dock.collectionsOpened() == opened);
	setup.answer(AirEvent::CollectionChanged);
	CHECK(dock.collectionsOpened() == opened + 1);
	CHECK(dock.settings().playerPlace == tapeloop::PlayerPlace::Window);

	// OBS opens a collection again to rename it, and says so only from the cleanup on.
	setup.answer(AirEvent::CollectionCleanup);
	setup.manager.load(collection);
	setup.answer(AirEvent::CollectionChanged);
	CHECK(dock.collectionsOpened() == opened + 1);

	// A new collection has no file to load yet.
	setup.answer(AirEvent::CollectionChanging);
	setup.answer(AirEvent::CollectionCleanup);
	setup.answer(AirEvent::CollectionChanged);
	CHECK(dock.collectionsOpened() == opened + 2);
	CHECK(dock.settings().playerPlace == tapeloop::PlayerPlace::Dock);

	setup.answer(AirEvent::ScriptingShutdown);
	setup.answer(AirEvent::CollectionCleanup);
	setup.answer(AirEvent::Exit);
	CHECK(dock.collectionsOpened() == opened + 2);
}

TEST_CASE_METHOD(ObsFixture, "OBS exiting lets go of what the composition made and ends the manager",
		 "[obs][sequence][air]")
{
	registerFade();
	EventSetup setup;
	setup.manager.onStreaming(true);
	REQUIRE(setup.manager.running());

	setup.answer(AirEvent::Exit);
	setup.checkCut();
	CHECK(setup.sequence->air().partSource(AirPhase::Outro) == nullptr);
	setup.answer(AirEvent::CollectionChanged);
	CHECK(setup.sequence->closed());
	// A manager that exited says nothing of the buffers stopping.
	setup.manager.onStreaming(false);
	CHECK(setup.host.stops == 0);
}

TEST_CASE("a failure letting go of a replay at exit still ends the manager", "[obs][sequence][air]")
{
	const tapeloop::test::LogCounter said("Letting go of the replay failed");
	int ended = 0;
	CHECK_NOTHROW(exitInOrder([] { throw std::runtime_error("no"); }, [&ended] { ++ended; }));
	CHECK(ended == 1);
	CHECK(said.lines == 1);
}

TEST_CASE("OBS's exit lets go of a replay before it ends the manager", "[obs][sequence][air]")
{
	std::vector<int> steps;
	exitInOrder([&steps] { steps.push_back(1); }, [&steps] { steps.push_back(2); });
	CHECK(steps == std::vector<int>{1, 2});
}

TEST_CASE_METHOD(ObsFixture, "buffers stopping takes a replay off air the way the user does", "[obs][sequence][air]")
{
	registerFade();
	EventSetup setup;
	setup.answer(AirEvent::BuffersStopped);
	CHECK(setup.phase() == AirPhase::Outro);
	CHECK(setup.sequence->air().onAir());
	CHECK_FALSE(setup.sequence->closed());
}

TEST_CASE_METHOD(ObsFixture, "a program faded to black cuts a replay on air with no outro", "[obs][sequence][air]")
{
	registerFade();
	ProgramSetup setup;
	setup.runTo(nullptr);
	setup.checkCut();
	CHECK_FALSE(setup.sequence->closed());
	CHECK_FALSE(setup.sequence->state().sequence().entries().empty());

	// Nothing refuses the next one, and coming back from black takes nothing off.
	setup.putOnAir();
	setup.runTo(setup.scene);
	setup.checkStillOn();
}

TEST_CASE_METHOD(ObsFixture, "a program faded to black ends a way back under way", "[obs][sequence][air]")
{
	registerFade();
	ProgramSetup setup;
	setup.sequence->takeOffAir();
	setup.sequence->skip();
	REQUIRE(setup.leaving());
	setup.runTo(nullptr);
	setup.checkCut();
	CHECK_FALSE(setup.leaving());
}

TEST_CASE_METHOD(ObsFixture, "a program gone black during a way back lets go of its last frame", "[obs][sequence][air]")
{
	registerFade();
	AirSetup setup;
	AirSettings air;
	air.back = {"", 20000ms};
	setAir(*setup.sequence, air);
	setup.putOnAir();
	CHECK(playing(*setup.sequence) == "a");
	const uint64_t onAir = setup.sequence->player()->state().clip;

	setup.sequence->takeOffAir();
	REQUIRE(setup.leaving());
	REQUIRE(setup.sequence->player()->state().loaded);

	setup.sequence->programWentBlack();
	CHECK_FALSE(setup.sequence->air().onAir());
	CHECK(cuedOn(*setup.sequence, setup.captured.id(), "a", onAir));
	CHECK(channelName().empty());
}

TEST_CASE_METHOD(ObsFixture, "a replay removed while on air plays no more once cut", "[obs][sequence][air]")
{
	AirSetup setup;
	setup.putOnAir();
	REQUIRE(setup.library.remove(setup.captured.id()));
	CHECK(setup.sequence->replayPlaying() == setup.captured.id());

	setup.sequence->programWentBlack();
	CHECK_FALSE(setup.sequence->air().onAir());
	CHECK(setup.sequence->replayPlaying() == 0);
}

TEST_CASE_METHOD(ObsFixture, "a program gone black during an intro or an outro ends the replay", "[obs][sequence][air]")
{
	registerFade();
	AirSetup setup;
	AirSettings air;
	air.intro = {AirMediaKind::Image, fileIn(setup.folder, "intro.png"), 20000ms};
	air.outro = {AirMediaKind::Image, fileIn(setup.folder, "outro.png"), 20000ms};
	setAir(*setup.sequence, air);
	REQUIRE(cuedOn(*setup.sequence, setup.captured.id(), "a"));
	const uint64_t before = setup.sequence->player()->state().clip;
	setup.putOnAir();
	REQUIRE(setup.phase() == AirPhase::Intro);
	SECTION("in the intro") {}
	SECTION("in the outro")
	{
		setup.sequence->skip();
		REQUIRE(setup.phase() == AirPhase::Source);
		setup.sequence->takeOffAir();
		REQUIRE(setup.phase() == AirPhase::Outro);
	}

	const auto isOff = [&] {
		return setup.phase() == AirPhase::Live && !setup.sequence->air().onAir() && !setup.leaving() &&
		       channelName().empty();
	};
	setup.sequence->programWentBlack();
	CHECK(isOff());
	REQUIRE(cuedOn(*setup.sequence, setup.captured.id(), "a", before));
	const uint64_t cued = setup.sequence->player()->state().clip;
	// Black again, with nothing on air to end, and the cue stays.
	setup.sequence->programWentBlack();
	CHECK(isOff());
	CHECK(holdsFor(300ms, isOff));
	CHECK(setup.sequence->cuedReplay() == setup.captured.id());
	CHECK(setup.sequence->player()->state().loaded);
	CHECK(setup.sequence->player()->state().clip == cued);

	setup.putOnAir();
	CHECK(setup.phase() == AirPhase::Intro);
	CHECK(setup.sequence->air().onAir());
	CHECK_FALSE(channelName().empty());
}

// A replay all white with a video outro, whose frames the test gives. The replay waits for the
// first of them longer than any test takes, unless told otherwise.
struct VideoOutroSetup : AirSetup {
	explicit VideoOutroSetup(std::chrono::milliseconds outroWait = 60s, std::chrono::milliseconds back = 50ms)
		: AirSetup([](bool) { return std::make_unique<WhiteDecoder>(); }, outroWait)
	{
		AirSettings air;
		air.into.duration = 50ms;
		air.outro = {AirMediaKind::Video, fileIn(folder, "outro.mp4")};
		air.back.duration = back;
		setAir(*sequence, air);
		source = obs_source_get_ref(sequence->air().partSource(AirPhase::Outro));
		REQUIRE(source);
	}

	AsyncMedia &outro() const { return AsyncMedia::of(source); }
	bool pending() const { return sequence->air().outroPending(); }
	PlayerState player() const { return sequence->player()->state(); }

	// Takes the replay off air, up to where the outro started and has no frame.
	void awaitOutro()
	{
		putOnAir();
		CHECK(playing(*sequence) == "a");
		sequence->takeOffAir();
		REQUIRE(runUntil([&] { return outro().starts() == 1; }));
		checkAwaiting();
	}

	void checkAwaiting() const
	{
		CHECK(phase() == AirPhase::Outro);
		CHECK(pending());
		CHECK(sequence->air().shown() == AirPhase::Source);
		CHECK(shownName() == "Tapeloop replay");
	}

	// Nothing keeps it showing, and it was stopped the times given.
	void checkLetGo(int stops) const
	{
		CHECK_FALSE(pending());
		CHECK_FALSE(obs_source_showing(source));
		CHECK_FALSE(obs_source_active(source));
		REQUIRE(waitFor([&] { return outro().stops() >= stops; }, 10s));
		waitForPasses(2);
		CHECK(outro().stops() == stops);
		CHECK_FALSE(outro().playing());
	}

	OBSSourceAutoRelease source;
};

TEST_CASE_METHOD(AsyncMediaFixture, "every pass from a replay to its video outro draws one or the other",
		 "[obs][sequence][air]")
{
	if (GENERATE(true, false)) {
		registerFade();
	}
	// Where the UI thread gets its turn, inside each pass or between them, and when the outro's
	// first frame comes: ahead of the tick that looks for it, or after it.
	const bool uiInside = GENERATE(true, false);
	const bool frameInside = GENERATE(true, false);
	CAPTURE(uiInside, frameInside);
	VideoOutroSetup setup;
	const Captured captured(setup.library, {"a"}, 2);
	AsyncMedia &outro = setup.outro();
	Passes passes;
	const auto pass = [&](const std::function<void()> &inside = {}) {
		std::string drawn = passes.next([&] {
			if (inside) {
				inside();
			}
			if (uiInside) {
				UiTasks::run();
			}
		});
		if (!uiInside) {
			UiTasks::run();
		}
		return drawn;
	};

	for (int replay = 1; replay <= 2; ++replay) {
		CAPTURE(replay);
		REQUIRE(setup.sequence->putOnAir(captured.id()));
		std::string drawn;
		for (int i = 0; i < 300 && setup.phase() == AirPhase::Source; ++i) {
			drawn = pass();
		}
		REQUIRE(setup.phase() == AirPhase::Outro);
		REQUIRE(drawn == kReplay);

		for (int i = 0; i < 3; ++i) {
			CHECK(pass() == kReplay);
		}
		CHECK(outro.starts() == replay);
		CHECK(setup.player().loaded);

		// One frame only, for longer than a pass, as a video slower than OBS has.
		const auto give = [&] {
			REQUIRE(outro.give(kFirstColor));
		};
		std::vector<std::string> cut;
		if (!frameInside) {
			give();
			cut.push_back(pass());
		} else {
			cut.push_back(pass(give));
		}
		for (int i = 0; i < 6; ++i) {
			cut.push_back(pass());
		}
		CAPTURE(cut);
		const auto first = std::find(cut.begin(), cut.end(), kFirstFrame);
		CHECK(first != cut.end());
		CHECK(std::all_of(cut.begin(), first, [](const std::string &name) { return name == kReplay; }));
		CHECK(std::all_of(first, cut.end(), [](const std::string &name) { return name == kFirstFrame; }));
		CHECK(outro.starts() == replay);
		CHECK_FALSE(setup.player().loaded);

		// As late after the first one as it was given.
		REQUIRE(outro.give(kLastColor));
		drawn = kFirstFrame;
		for (int i = 0; i < 300 && drawn == kFirstFrame; ++i) {
			drawn = pass();
		}
		CHECK(drawn == kLastFrame);
		REQUIRE(outro.finish());
		CHECK(outro.stops() == replay - 1);
		for (int i = 0; i < 300 && setup.sequence->air().onAir(); ++i) {
			pass();
		}
		REQUIRE_FALSE(setup.sequence->air().onAir());
		CHECK(setup.phase() == AirPhase::Live);
		pass();
		CHECK(pass() == kNothing);
		CHECK(outro.stops() == replay);
		CHECK_FALSE(obs_source_showing(setup.source));
	}
}

TEST_CASE_METHOD(AsyncMediaFixture, "a replay taken off air plays on until its outro has a frame",
		 "[obs][sequence][air]")
{
	registerFade();
	VideoOutroSetup setup;
	setup.awaitOutro();
	ReplayPlayer &player = *setup.sequence->player();
	const uint64_t clip = setup.player().clip;
	SECTION("left alone")
	{
		const size_t frame = setup.player().frame;
		CHECK(playerUntil(*setup.sequence, [&](const PlayerState &state) { return state.frame > frame + 2; }));
		CHECK(setup.player().playing);
	}
	SECTION("moved about by its controls")
	{
		player.reverse();
		player.step(-1);
		player.seekFromStart(200ms);
		CHECK(playerUntil(*setup.sequence, [](const PlayerState &state) { return !state.playing; }));
	}
	SECTION("played to the end of its clip")
	{
		player.seek(setup.player().end - 100ms);
		player.play();
		CHECK(playerUntil(*setup.sequence, [](const PlayerState &state) { return state.ended; }));
	}
	CHECK(holdsFor(200ms, [&] { return setup.pending() && setup.phase() == AirPhase::Outro; }));
	setup.checkAwaiting();
	CHECK(setup.player().loaded);
	CHECK(setup.player().clip == clip);
	CHECK(setup.sequence->playbackBytes() > 0);
	// Its list, on the other hand, changes nothing any more.
	setup.sequence->setEntries({{"a", false}});
	setup.checkAwaiting();

	REQUIRE(setup.outro().give(kFirstColor));
	REQUIRE(runUntil([&] { return !setup.pending(); }));
	CHECK(setup.phase() == AirPhase::Outro);
	CHECK(setup.sequence->air().shown() == AirPhase::Outro);
	CHECK(shownName() == "Tapeloop outro");
	CHECK(playerUntil(*setup.sequence, [](const PlayerState &state) { return !state.loaded; }));
	CHECK(setup.sequence->playbackBytes() == 0);
	REQUIRE(setup.outro().finish());
	REQUIRE(runUntil([&] { return !setup.sequence->air().onAir(); }));
	CHECK(setup.outro().starts() == 1);
	setup.checkLetGo(1);
}

TEST_CASE_METHOD(AsyncMediaFixture, "a replay that waits for its outro is on air until the outro shows",
		 "[obs][sequence][air]")
{
	registerFade();
	VideoOutroSetup setup;
	SequencePlayer &sequence = *setup.sequence;
	const std::filesystem::path manifest =
		tapeloop::ReplayWriter()
			.write(captureOf(setup.folder.path() / "found", {sourceOf("a", makeGops(120))}))
			.manifest;
	EventHost host;
	CaptureManager manager(host);
	setup.awaitOutro();
	const uint64_t clip = setup.player().clip;
	const uint64_t held = sequence.playbackBytes();
	REQUIRE(held > 0);

	// Another replay to cue, which the store has to read first, and another outro.
	const uint64_t found = addFound(setup.library, manifest);
	REQUIRE(setup.library.pick(found));
	AirSettings air;
	air.outro = {AirMediaKind::Image, fileIn(setup.folder, "outro.png"), 20000ms};
	sequence.setAir(air);
	const uint64_t reads = setup.store.readsDone();
	pollReplays(sequence, manager);
	REQUIRE(waitFor([&] { return setup.store.readsDone() > reads; }, 10s));
	waitForPasses(2);
	REQUIRE(UiTasks::run() > 0);
	pollReplays(sequence, manager);

	setup.checkAwaiting();
	CHECK(sequence.cuedReplay() == 0);
	CHECK(sequence.replayPlaying() == setup.captured.id());
	CHECK(manager.playbackBytes() == held);
	CHECK(sequence.air().partSource(AirPhase::Outro) == setup.source);
	const size_t frame = setup.player().frame;
	CHECK(playerUntil(sequence, [&](const PlayerState &state) { return state.frame > frame + 2; }));
	CHECK(setup.player().clip == clip);

	REQUIRE(setup.outro().give(kFirstColor));
	REQUIRE(runUntil([&] { return !setup.pending(); }));
	CHECK(shownName() == "Tapeloop outro");
	pollReplays(sequence, manager);
	CHECK(manager.playbackBytes() == 0);
	CHECK(playerUntil(sequence, [](const PlayerState &state) { return !state.loaded; }));
	CHECK(sequence.cuedReplay() == 0);

	REQUIRE(setup.outro().finish());
	CHECK(cuedOn(sequence, found, "a", clip));
	CHECK(runUntil([&] {
		return sequence.air().hasOutro() && sequence.air().partSource(AirPhase::Outro) != setup.source;
	}));
}

TEST_CASE_METHOD(AsyncMediaFixture, "a replay waits for its outro on the picture its next source waits on",
		 "[obs][sequence][air]")
{
	ColorSetup setup(60s);
	SequencePlayer &sequence = *setup.sequence;
	const bool again = GENERATE(false, true);
	AirSettings air;
	air.into.duration = 50ms;
	air.outro = {AirMediaKind::Video, fileIn(setup.folder, "outro.mp4")};
	air.back.duration = again ? 20000ms : 50ms;
	setAir(sequence, air);
	const OBSSourceAutoRelease source = obs_source_get_ref(sequence.air().partSource(AirPhase::Outro));
	REQUIRE(source);
	AsyncMedia &outro = AsyncMedia::of(source);
	const Captured captured(setup.library, {"a", "b", "c"}, 120, kColorApart);
	std::optional<PassWatch> passes(std::in_place, sequence);
	REQUIRE(sequence.putOnAir(captured.id()));
	REQUIRE(passes->untilDrawn('1'));
	const uint64_t first = setup.clip();

	setup.gate.close(1);
	sequence.skip();
	REQUIRE(sequence.state().source() == "b");
	REQUIRE_FALSE(passes->afterClip(first, 1).empty());
	const uint64_t clip = setup.clip();
	sequence.takeOffAir();
	REQUIRE(runUntil([&] { return outro.starts() == 1; }));
	const auto stillWaits = [&] {
		CHECK(sequence.air().outroPending());
		const std::string waiting = passes->afterClip(first, 3);
		CHECK(waiting == std::string(std::max<size_t>(waiting.size(), 3), '1'));
		CHECK_FALSE(sequence.player()->state().drawn);
		CHECK(setup.clip() == clip);
	};
	stillWaits();

	// White, which is no color of the replay's.
	constexpr uint32_t kOutroColor = 0xffffffff;
	bool shows = true;
	bool drawsNext = false;
	char nextStartsOn = '1';
	SECTION("the source has one before the outro")
	{
		drawsNext = true;
	}
	SECTION("the outro has one before the source") {}
	SECTION("the list changes meanwhile")
	{
		REQUIRE(sequence.setShown("b", false));
		REQUIRE(sequence.move(0, 2));
		stillWaits();
		sequence.setEntries({{"c", true}, {"a", false}});
		stillWaits();
		drawsNext = true;
		nextStartsOn = '3';
	}
	SECTION("it is skipped")
	{
		sequence.skip();
		shows = false;
	}
	SECTION("it is taken off air again")
	{
		sequence.takeOffAir();
		shows = false;
	}
	if (drawsNext) {
		setup.gate.open();
		REQUIRE(passes->untilDrawn('2'));
		CHECK(sequence.air().outroPending());
	}
	if (shows) {
		REQUIRE(outro.give(kOutroColor));
		REQUIRE(runUntil([&] { return !sequence.air().outroPending(); }));
		REQUIRE(passes->untilDrawn('i'));
		CHECK(playerUntil(sequence, [](const PlayerState &state) { return !state.loaded; }));
		REQUIRE(outro.finish());
		REQUIRE(runUntil([&] { return sequence.state().phase() == AirPhase::Live; }));
	}
	CHECK(sequence.state().phase() == AirPhase::Live);
	CHECK_FALSE(sequence.air().outroPending());

	// Nothing of that picture comes back, not even for the next replay to start on.
	setup.gate.close(0);
	if (again) {
		REQUIRE(sequence.air().leaving());
		REQUIRE(sequence.putOnAir(captured.id()));
		REQUIRE(sequence.state().phase() == AirPhase::Source);
	} else {
		REQUIRE(runUntil([&] { return !sequence.air().onAir(); }));
	}
	REQUIRE(passes->untilDrawn('-'));
	waitForPasses(10);
	const std::string drawn = passes->drawn();
	CAPTURE(drawn);
	CHECK(drawn.back() == '-');
	CHECK_FALSE(hasGap(drawn));
	CHECK((drawn.find('i') != std::string::npos) == shows);
	CHECK((drawn.find('2') != std::string::npos) == drawsNext);
	setup.gate.open();
	if (again) {
		CHECK(passes->untilDrawn(nextStartsOn));
	}
	CHECK(outro.starts() == 1);
	passes.reset();
}

TEST_CASE_METHOD(AsyncMediaFixture, "a replay cut short as it waits for its outro goes back without it",
		 "[obs][sequence][air]")
{
	registerFade();
	VideoOutroSetup setup(60s, 20000ms);
	setup.awaitOutro();
	SECTION("by a skip")
	{
		setup.sequence->skip();
	}
	SECTION("by taking it off air again")
	{
		setup.sequence->takeOffAir();
	}
	SECTION("by either, with the cut on its way to the UI thread")
	{
		const bool skip = GENERATE(false, true);
		REQUIRE(setup.outro().give(kFirstColor));
		REQUIRE(waitFor([] { return UiTasks::pending() > 0; }, 10s));
		if (skip) {
			setup.sequence->skip();
		} else {
			setup.sequence->takeOffAir();
		}
	}
	CHECK(setup.phase() == AirPhase::Live);
	REQUIRE(setup.leaving());
	const OBSSourceAutoRelease out = obs_get_output_source(kAirChannel);
	const auto fromReplay = [&] {
		const OBSSourceAutoRelease from = obs_transition_get_source(out, OBS_TRANSITION_SOURCE_A);
		return from && from == setup.sequence->source();
	};
	CHECK(fromReplay());
	setup.checkLetGo(1);
	CHECK(holdsFor(200ms, [&] { return setup.leaving() && fromReplay(); }));
	CHECK(setup.player().loaded);

	// It is as good as new for the next one.
	setup.putOnAir();
	setup.sequence->takeOffAir();
	REQUIRE(runUntil([&] { return setup.outro().starts() == 2; }));
	setup.checkAwaiting();
	REQUIRE(setup.outro().give(kFirstColor));
	CHECK(runUntil([&] { return shownName() == "Tapeloop outro"; }));
}

TEST_CASE_METHOD(AsyncMediaFixture, "a replay that waits for its outro leaves the channel to a source that takes it",
		 "[obs][sequence][air]")
{
	if (GENERATE(true, false)) {
		registerFade();
	}
	VideoOutroSetup setup;
	setup.awaitOutro();
	const uint64_t onAir = setup.player().clip;
	if (GENERATE(false, true)) {
		// The cut comes to the UI thread before the word that the channel is lost.
		REQUIRE(setup.outro().give(kFirstColor));
		REQUIRE(waitFor([] { return UiTasks::pending() > 0; }, 10s));
	}
	const OBSSourceAutoRelease other =
		obs_source_create_private(tapeloop::test::kTestPatternId, "Another plugin", nullptr);
	REQUIRE(other);
	obs_set_output_source(kAirChannel, other);

	REQUIRE(runUntil([&] { return setup.phase() == AirPhase::Live; }));
	CHECK_FALSE(setup.sequence->air().onAir());
	CHECK(channelName() == "Another plugin");
	CHECK(cuedOn(*setup.sequence, setup.captured.id(), "a", onAir));
	setup.checkLetGo(1);
	CHECK(channelName() == "Another plugin");
	obs_set_output_source(kAirChannel, nullptr);
}

TEST_CASE_METHOD(AsyncMediaFixture, "a replay that waits for its outro goes off air at once when it has to",
		 "[obs][sequence][air]")
{
	registerFade();
	VideoOutroSetup setup;
	setup.awaitOutro();
	if (GENERATE(false, true)) {
		REQUIRE(setup.outro().give(kFirstColor));
		REQUIRE(waitFor([] { return UiTasks::pending() > 0; }, 10s));
	}
	SECTION("as the program goes black")
	{
		setup.sequence->programWentBlack();
		CHECK(setup.phase() == AirPhase::Live);
		setup.checkLetGo(1);
		CHECK(cuedOn(*setup.sequence, setup.captured.id(), "a"));
	}
	SECTION("as the scene collection closes")
	{
		setup.sequence->close();
		CHECK(setup.phase() == AirPhase::Live);
		setup.checkLetGo(1);
		CHECK(playerUntil(*setup.sequence, [](const PlayerState &state) { return !state.loaded; }));
	}
	SECTION("as OBS shuts down")
	{
		setup.sequence->destroyAir();
		CHECK(setup.sequence->air().partSource(AirPhase::Outro) == nullptr);
		setup.checkLetGo(1);
	}
	CHECK(channelName().empty());
	UiTasks::run();
	CHECK(channelName().empty());
	CHECK_FALSE(setup.sequence->air().onAir());
}

TEST_CASE_METHOD(AsyncMediaFixture, "a video outro with no frame takes over all the same after a second",
		 "[obs][sequence][air]")
{
	registerFade();
	VideoOutroSetup setup(kOutroWait);
	SECTION("still opening its file")
	{
		setup.outro().delayOpening();
	}
	SECTION("never having started")
	{
		setup.outro().refuse();
	}
	setup.putOnAir();
	CHECK(playing(*setup.sequence) == "a");
	const auto start = std::chrono::steady_clock::now();
	const auto sinceStart = [&] {
		return std::chrono::steady_clock::now() - start;
	};
	setup.sequence->takeOffAir();
	setup.checkAwaiting();
	REQUIRE(runUntil([&] { return !setup.pending(); }));
	CHECK(sinceStart() >= 990ms);
	CHECK(sinceStart() < 3000ms);
	CHECK(setup.phase() == AirPhase::Outro);
	CHECK(shownName() == "Tapeloop outro");
	CHECK(playerUntil(*setup.sequence, [](const PlayerState &state) { return !state.loaded; }));

	// From there on as any video that shows nothing, for five seconds in all.
	REQUIRE(runUntil([&] { return setup.phase() != AirPhase::Outro; }));
	CHECK(sinceStart() >= 4900ms);
	CHECK(sinceStart() < 5900ms);
	REQUIRE(runUntil([&] { return !setup.sequence->air().onAir(); }));
	setup.outro().open();
	REQUIRE(runUntil([&] { return !setup.outro().playing(); }));
	setup.checkLetGo(1);
}

TEST_CASE_METHOD(AsyncMediaFixture, "a video outro whose frame comes as the wait runs out keeps it",
		 "[obs][sequence][air]")
{
	registerFade();
	VideoOutroSetup setup(kOutroWait);
	const Captured captured(setup.library, {"a"}, 2);
	AsyncMedia &outro = setup.outro();
	Passes passes;
	const auto pass = [&] {
		std::string drawn = passes.next([] {});
		UiTasks::run();
		return drawn;
	};
	REQUIRE(setup.sequence->putOnAir(captured.id()));
	for (int i = 0; i < 300 && outro.starts() == 0; ++i) {
		pass();
	}
	REQUIRE(outro.starts() == 1);
	// Up to the tick that asks for the cut, which the UI thread is late to make.
	std::string drawn;
	for (int i = 0; i < 300 && UiTasks::pending() == 0; ++i) {
		drawn = passes.next([] {});
	}
	REQUIRE(UiTasks::pending() != 0);
	REQUIRE(setup.pending());
	CHECK(drawn == kReplay);

	REQUIRE(outro.give(kFirstColor));
	passes.next([] {});
	UiTasks::run();
	CHECK_FALSE(setup.pending());
	std::vector<std::string> after;
	for (int i = 0; i < 6; ++i) {
		after.push_back(pass());
	}
	CAPTURE(after);
	CHECK(std::all_of(after.begin(), after.end(), [](const std::string &name) { return name == kFirstFrame; }));
	CHECK(outro.starts() == 1);

	// And it ends as any other.
	CHECK(setup.phase() == AirPhase::Outro);
	REQUIRE(outro.finish());
	for (int i = 0; i < 300 && setup.sequence->air().onAir(); ++i) {
		pass();
	}
	CHECK_FALSE(setup.sequence->air().onAir());
	CHECK(outro.starts() == 1);
}

TEST_CASE_METHOD(AsyncMediaFixture, "an outro of sound alone plays from its start once on air", "[obs][sequence][air]")
{
	registerFade();
	VideoOutroSetup setup(kOutroWait);
	setup.putOnAir();
	CHECK(playing(*setup.sequence) == "a");
	setup.sequence->takeOffAir();
	// The UI thread is not let cut to it here.
	REQUIRE(waitFor([&] { return setup.outro().starts() == 1; }, 10s));
	SECTION("longer than the wait") {}
	SECTION("shorter")
	{
		REQUIRE(setup.outro().finish());
	}
	REQUIRE(runUntil([&] { return !setup.pending(); }));
	CHECK(setup.phase() == AirPhase::Outro);
	CHECK(shownName() == "Tapeloop outro");
	REQUIRE(waitFor([&] { return setup.outro().starts() == 2; }, 10s));
	CHECK(holdsFor(200ms, [&] { return setup.phase() == AirPhase::Outro; }));

	REQUIRE(setup.outro().finish());
	const auto end = std::chrono::steady_clock::now();
	REQUIRE(runUntil([&] { return setup.phase() != AirPhase::Outro; }));
	CHECK(std::chrono::steady_clock::now() - end < 1500ms);
	REQUIRE(runUntil([&] { return !setup.sequence->air().onAir(); }));
	CHECK(setup.outro().starts() == 2);
	setup.checkLetGo(1);
}

TEST_CASE_METHOD(AsyncMediaFixture, "a video outro still shows off air as it reaches the channel",
		 "[obs][sequence][air]")
{
	// With no fade to put it in, it is what the channel is given.
	VideoOutroSetup setup;
	setup.awaitOutro();
	struct Arrival {
		obs_source_t *outro;
		std::atomic<int> times{0};
		std::atomic<bool> showing{true};
	} arrival{setup.source};
	const auto changed = [](void *param, calldata_t *call) noexcept {
		auto &seen = *static_cast<Arrival *>(param);
		if (calldata_ptr(call, "source") == seen.outro) {
			++seen.times;
			seen.showing = seen.showing && obs_source_showing(seen.outro);
		}
	};
	// Said before the channel takes hold of the source.
	signal_handler_connect(obs_get_signal_handler(), "channel_change", changed, &arrival);
	REQUIRE(setup.outro().give(kFirstColor));
	const bool cut = runUntil([&] { return !setup.pending(); });
	signal_handler_disconnect(obs_get_signal_handler(), "channel_change", changed, &arrival);
	CHECK(cut);
	CHECK(arrival.times == 1);
	CHECK(arrival.showing);
	CHECK(channelName() == "Tapeloop outro");
}

// The composition on its own, as the sequence shows an outro with no replay before it only
// when none of the replay's sources can play.
struct CompositionSetup {
	struct Listener final : AirListener {
		void outroShown() override { ++outros; }
		void partEnded() override { ++ends; }
		void wentOffAir() override {}
		int outros = 0;
		int ends = 0;
	};

	explicit CompositionSetup(std::chrono::milliseconds outroWait = 60s,
				  const char *replayId = tapeloop::test::kTestPatternId,
				  const char *outroHolds = "unread")
		: replay(obs_source_create_private(replayId, "A replay", nullptr))
	{
		registerFade();
		REQUIRE(replay);
		air.emplace(replay, store, listener, outroWait);
		AirSettings settings;
		settings.intro = {AirMediaKind::Image, fileIn(folder, "intro.png"), 20000ms};
		settings.outro = {AirMediaKind::Video, fileIn(folder, "outro.mp4")};
		std::ofstream(settings.outro.path) << outroHolds;
		settings.back.duration = 20000ms;
		air->setSettings(settings);
		REQUIRE(waitFor(
			[&] {
				air->takeLooks();
				return air->hasIntro() && air->hasOutro();
			},
			10s));
		source = obs_source_get_ref(air->partSource(AirPhase::Outro));
		REQUIRE(source);
	}

	~CompositionSetup()
	{
		air.reset();
		source = nullptr;
		obs_wait_for_destroy_queue();
	}

	CompositionSetup(const CompositionSetup &) = delete;
	CompositionSetup &operator=(const CompositionSetup &) = delete;
	CompositionSetup(CompositionSetup &&) = delete;
	CompositionSetup &operator=(CompositionSetup &&) = delete;

	AsyncMedia &outro() const { return AsyncMedia::of(source); }

	const UiTasks ui;
	const TempDirectory folder;
	const OBSSourceAutoRelease replay;
	ReplayStore store;
	Listener listener;
	std::optional<AirComposition> air;
	OBSSourceAutoRelease source;
};

TEST_CASE_METHOD(AsyncMediaFixture, "a video outro is made not to play until it is shown", "[obs][sequence][air]")
{
	const CompositionSetup setup;
	waitForPasses(2);
	CHECK_FALSE(setup.outro().playing());
	CHECK(setup.outro().starts() == 0);

	// Going on air by itself starts nothing over.
	const OBSDataAutoRelease settings = obs_source_get_settings(setup.source);
	const auto says = [&](const char *name, bool value) {
		return obs_data_has_user_value(settings, name) && obs_data_get_bool(settings, name) == value;
	};
	CHECK(says("restart_on_activate", false));
	CHECK(says("is_local_file", true));
	CHECK(says("looping", false));
	CHECK(says("clear_on_media_end", false));
	CHECK(says("close_when_inactive", false));
}

TEST_CASE_METHOD(AsyncMediaFixture, "a video outro with nothing to wait behind goes on air at once and starts once",
		 "[obs][sequence][air]")
{
	CompositionSetup setup;
	AirComposition &air = *setup.air;
	air.prepare();
	SECTION("with nothing on air") {}
	SECTION("during a way back")
	{
		air.show(AirPhase::Source);
		REQUIRE(air.leave());
	}
	air.show(AirPhase::Outro);
	CHECK_FALSE(air.outroPending());
	CHECK(channelName() == "Tapeloop in");
	CHECK(shownName() == "Tapeloop outro");
	REQUIRE(waitFor([&] { return setup.outro().starts() >= 1; }, 10s));
	waitForPasses(2);
	CHECK(setup.outro().starts() == 1);
	CHECK(setup.outro().playing());
	CHECK(setup.listener.outros == 0);

	// Its last frame stays through its own way back, in which it can start over.
	REQUIRE(air.leave());
	waitForPasses(2);
	CHECK(setup.outro().stops() == 0);
	air.show(AirPhase::Outro);
	REQUIRE(waitFor([&] { return setup.outro().starts() >= 2; }, 10s));

	// Another replay takes its place there.
	REQUIRE(air.leave());
	air.show(AirPhase::Source);
	REQUIRE(waitFor([&] { return setup.outro().stops() >= 1; }, 10s));
	waitForPasses(2);
	CHECK(setup.outro().starts() == 2);
	CHECK(setup.outro().stops() == 1);
	CHECK_FALSE(obs_source_showing(setup.source));
}

TEST_CASE_METHOD(AsyncMediaFixture, "a video outro on air before its file is open plays whole", "[obs][sequence][air]")
{
	CompositionSetup setup(100ms);
	AirComposition &air = *setup.air;
	AsyncMedia &outro = setup.outro();
	outro.delayOpening();
	const bool pictured = GENERATE(true, false);
	const int length = pictured ? GENERATE(0, 1000) : 1000;
	CAPTURE(pictured, length);
	outro.setLength(length);
	if (pictured) {
		// As a slideshow, whose time stands still from one frame to the next.
		outro.setFrameTime(5000);
	}
	air.prepare();
	SECTION("shown at once") {}
	SECTION("cut to after the wait")
	{
		air.show(AirPhase::Source);
	}
	air.show(AirPhase::Outro);
	REQUIRE(runUntil([&] { return air.shown() == AirPhase::Outro && outro.starts() > 0; }));

	const auto goesOn = [&] {
		return setup.listener.ends == 0;
	};
	CHECK(holdsFor(1000ms, goesOn));
	outro.open();
	REQUIRE(outro.finishStopped());
	if (pictured) {
		REQUIRE(outro.give(kFirstColor));
	}
	// Past the end of a play of its length that counted from the start.
	CHECK(holdsFor(pictured && length > 0 ? 2500ms : 1000ms, goesOn));
	REQUIRE(outro.finish());
	const auto end = std::chrono::steady_clock::now();
	REQUIRE(runUntil([&] { return setup.listener.ends == 1; }));
	CHECK(std::chrono::steady_clock::now() - end < 1500ms);
}

TEST_CASE_METHOD(AsyncMediaFixture, "a video outro still opening its file is stopped once it has",
		 "[obs][sequence][air]")
{
	CompositionSetup setup(100ms, tapeloop::test::kTestPatternId, kUnopenedFile);
	AirComposition &air = *setup.air;
	AsyncMedia &outro = setup.outro();
	const auto playing = [&] {
		return outro.playing();
	};
	SECTION("never shown") {}
	SECTION("skipped")
	{
		air.show(AirPhase::Outro);
		REQUIRE(runUntil([&] { return outro.starts() == 1; }));
		SECTION("back to the replay")
		{
			air.show(AirPhase::Source);
		}
		SECTION("off air")
		{
			air.cut();
		}
	}
	SECTION("on air by then")
	{
		air.show(AirPhase::Outro);
		CHECK(holdsFor(300ms, playing));
		outro.open();
		CHECK(holdsFor(500ms, playing));
		return;
	}
	CHECK(holdsFor(500ms, playing));
	outro.open();
	CHECK(runUntil([&] { return !outro.playing(); }));
}

TEST_CASE_METHOD(AsyncMediaFixture, "a video outro is made again only when OBS gave up on its file",
		 "[obs][sequence][air]")
{
	CompositionSetup setup(100ms, tapeloop::test::kTestPatternId, kUnopenedFile);
	AirComposition &air = *setup.air;
	AsyncMedia &outro = setup.outro();
	const auto playOut = [&] {
		const int ends = setup.listener.ends;
		REQUIRE(air.show(AirPhase::Outro));
		REQUIRE(runUntil([&] { return setup.listener.ends > ends; }));
		air.cut();
	};
	const auto made = [&] {
		air.prepare();
		return air.partSource(AirPhase::Outro);
	};
	// Any stop would have been asked for by the end of it.
	const auto rest = [] {
		holdsFor(300ms, [] { return true; });
	};
	SECTION("before its time on air")
	{
		rest();
		REQUIRE(outro.finish());
		CHECK_FALSE(air.show(AirPhase::Outro));
		CHECK_FALSE(air.onAir());
	}
	SECTION("after it")
	{
		playOut();
		rest();
		CHECK(made() == setup.source);
		REQUIRE(outro.finish());
	}
	SECTION("which it had not")
	{
		playOut();
		outro.open();
		REQUIRE(runUntil([&] { return !outro.playing(); }));
		CHECK(made() == setup.source);
		// Stopped and started in the same tick, it says the end of that stop.
		air.show(AirPhase::Outro);
		REQUIRE(runUntil([&] { return outro.starts() == 2; }));
		air.cut();
		air.show(AirPhase::Outro);
		REQUIRE(runUntil([&] { return outro.starts() == 3; }));
		REQUIRE(outro.finishStopped());
		air.cut();
		CHECK_FALSE(air.unplayableOutro().empty());
		CHECK(made() == setup.source);
		return;
	}
	CHECK_FALSE(air.unplayableOutro().empty());
	const OBSSourceAutoRelease again = obs_source_get_ref(made());
	REQUIRE(again);
	CHECK(again != setup.source);

	// Its file is right by now.
	AsyncMedia &right = AsyncMedia::of(again);
	right.open();
	air.show(AirPhase::Outro);
	REQUIRE(runUntil([&] { return right.starts() == 1; }));
	REQUIRE(right.give(kFirstColor));
	REQUIRE(runUntil([&] { return obs_source_get_width(again) != 0; }));
	const int ends = setup.listener.ends;
	REQUIRE(right.finish());
	REQUIRE(runUntil([&] { return setup.listener.ends > ends; }));
	air.cut();
	CHECK(air.unplayableOutro().empty());
	CHECK(made() == again);
}

TEST_CASE_METHOD(AsyncMediaFixture, "a video outro OBS gave up on does not go on air", "[obs][sequence][air]")
{
	CompositionSetup setup(60s, tapeloop::test::kTestPatternId, kUnopenedFile);
	AirComposition &air = *setup.air;
	const std::string path = (setup.folder.path() / "outro.mp4").string();
	const auto staysOff = [&] {
		return !air.outroPending() && air.shown() == AirPhase::Source && shownName() == "A replay";
	};
	REQUIRE(setup.outro().finish());
	CHECK(air.unplayableOutro().empty());
	air.show(AirPhase::Source);
	CHECK_FALSE(air.show(AirPhase::Outro));
	CHECK(staysOff());
	CHECK(air.unplayableOutro() == path);
	air.cut();

	air.prepare();
	const OBSSourceAutoRelease again = obs_source_get_ref(air.partSource(AirPhase::Outro));
	REQUIRE(again);
	REQUIRE(again != setup.source);
	AsyncMedia &outro = AsyncMedia::of(again);
	air.show(AirPhase::Source);
	SECTION("as it cannot open it again")
	{
		REQUIRE(outro.finish());
		CHECK_FALSE(air.show(AirPhase::Outro));
		CHECK(staysOff());
		CHECK(outro.starts() == 0);
		CHECK(holdsFor(300ms, [&] { return setup.listener.ends == 0; }));
	}
	SECTION("as it gives up while the replay waits for the outro")
	{
		CHECK(air.show(AirPhase::Outro));
		CHECK(air.outroPending());
		CHECK(holdsFor(300ms, [&] { return setup.listener.ends == 0; }));
		REQUIRE(outro.finish());
		REQUIRE(runUntil([&] { return setup.listener.ends > 0; }));
		CHECK(staysOff());
		// It ends once.
		CHECK(holdsFor(500ms, [&] { return setup.listener.ends == 1; }));
		CHECK(setup.listener.outros == 0);
		CHECK(air.leave());
	}
	SECTION("unless it opened")
	{
		outro.open();
		REQUIRE(runUntil([&] { return !outro.playing(); }));
		CHECK(air.show(AirPhase::Outro));
		CHECK(air.outroPending());
		return;
	}
	CHECK(air.unplayableOutro() == path);
}

TEST_CASE_METHOD(AsyncMediaFixture, "a video whose play ends back at zero is not left out", "[obs][sequence][air]")
{
	const bool silent = GENERATE(false, true);
	CAPTURE(silent);
	CompositionSetup setup(200ms, tapeloop::test::kTestPatternId, silent ? tapeloop::test::kSilentFile : "heard");
	AirComposition &air = *setup.air;
	air.show(AirPhase::Source);
	REQUIRE(air.show(AirPhase::Outro));
	REQUIRE(runUntil([&] { return setup.outro().starts() == 1; }));
	if (silent) {
		REQUIRE(setup.outro().give(kFirstColor));
	}
	REQUIRE(runUntil([&] { return !air.outroPending(); }));
	waitForPasses(3);
	setup.outro().delayOpening();
	REQUIRE(setup.outro().finish());
	REQUIRE(runUntil([&] { return setup.listener.ends > 0; }));

	// On its way back to live, so the outro is not made again.
	REQUIRE(air.leave());
	air.prepare();
	REQUIRE(air.partSource(AirPhase::Outro) == setup.source);
	setup.outro().open();
	air.show(AirPhase::Source);
	CHECK(air.show(AirPhase::Outro));
}

TEST_CASE_METHOD(AsyncMediaFixture, "a video whose file stopped being readable is opened again", "[obs][sequence][air]")
{
	CompositionSetup setup;
	AirComposition &air = *setup.air;
	AsyncMedia &outro = setup.outro();
	const auto takeOver = [&] {
		air.show(AirPhase::Source);
		REQUIRE(air.show(AirPhase::Outro));
		REQUIRE(runUntil([&] { return outro.starts() == 1; }));
		REQUIRE(outro.give(kFirstColor));
		REQUIRE(runUntil([&] { return !air.outroPending(); }));
	};
	const auto playOut = [&](auto &&end) {
		const int ends = setup.listener.ends;
		takeOver();
		end(std::chrono::steady_clock::now());
		REQUIRE(runUntil([&] { return setup.listener.ends > ends; }));
		air.cut();
	};
	const auto madeAgain = [&] {
		air.prepare();
		return air.partSource(AirPhase::Outro) != setup.source;
	};
	const auto breakOff = [&](auto) {
		REQUIRE(outro.breakOff());
	};
	SECTION("in the middle of a play")
	{
		outro.setLength(60000);
		playOut(breakOff);
		CHECK(madeAgain());
		CHECK(air.unplayableOutro().empty());
	}
	SECTION("with nothing left to play")
	{
		// Broken off where nobody watched it, it starts and says no more.
		outro.setLength(200);
		takeOver();
		{
			const TicksHeld held;
			air.cut();
			REQUIRE(outro.breakOff());
		}
		air.show(AirPhase::Outro);
		REQUIRE(runUntil([&] { return setup.listener.ends > 0; }));
		air.cut();
		CHECK(madeAgain());
	}
	SECTION("and given up on if it cannot be opened")
	{
		outro.setLength(60000);
		playOut(breakOff);
		std::ofstream(setup.folder.path() / "outro.mp4") << tapeloop::test::kBrokenFile;
		CHECK(madeAgain());
		const OBSSourceAutoRelease again = obs_source_get_ref(air.partSource(AirPhase::Outro));
		waitForPasses(30);
		air.show(AirPhase::Source);
		CHECK_FALSE(air.show(AirPhase::Outro));
	}
	SECTION("unlike one that played to its end")
	{
		const bool timed = GENERATE(false, true);
		CAPTURE(timed);
		outro.setLength(timed ? 1000 : 0);
		playOut([&](auto start) {
			std::this_thread::sleep_until(start + (timed ? 1000ms : 0ms));
			REQUIRE(outro.finish());
		});
		CHECK_FALSE(madeAgain());
	}
}

TEST_CASE_METHOD(AsyncMediaFixture, "a video intro that only starts is opened again", "[obs][sequence][air]")
{
	registerFade();
	AirSetup setup;
	AirSettings air;
	air.intro = {AirMediaKind::Video, fileIn(setup.folder, "intro.mp4")};
	setAir(*setup.sequence, air);
	const OBSSourceAutoRelease source = obs_source_get_ref(setup.sequence->air().partSource(AirPhase::Intro));
	REQUIRE(source);
	AsyncMedia &intro = AsyncMedia::of(source);
	intro.setLength(200);
	setup.putOnAir();
	REQUIRE(runUntil([&] { return intro.starts() == 1; }));
	REQUIRE(intro.give(kFirstColor));
	REQUIRE(runUntil([&] { return obs_source_get_width(source) != 0; }));
	{
		// Its file stopped being readable as it was skipped.
		const TicksHeld held;
		setup.sequence->skip();
		REQUIRE(intro.breakOff());
	}
	setup.sequence->programWentBlack();

	setup.putOnAir();
	REQUIRE(setup.sequence->air().partSource(AirPhase::Intro) == source);
	REQUIRE(runUntil([&] { return setup.phase() == AirPhase::Source; }));
	CHECK(obs_source_get_width(source) != 0);
	setup.sequence->programWentBlack();

	setup.putOnAir();
	CHECK(setup.sequence->air().partSource(AirPhase::Intro) != source);
}

TEST_CASE_METHOD(AsyncMediaFixture, "a video ends at once when OBS gave up on its file before it started",
		 "[obs][sequence][air]")
{
	CompositionSetup setup(60s, tapeloop::test::kTestPatternId, kUnopenedFile);
	AirComposition &air = *setup.air;
	const auto start = std::chrono::steady_clock::now();
	{
		const TicksHeld held;
		CHECK(air.show(AirPhase::Outro));
		REQUIRE(setup.outro().starts() == 0);
		REQUIRE(setup.outro().finish());
	}
	REQUIRE(runUntil([&] { return setup.listener.ends > 0; }));
	CHECK(std::chrono::steady_clock::now() - start < 2500ms);
	CHECK(holdsFor(500ms, [&] { return setup.listener.ends == 1; }));
	CHECK_FALSE(air.unplayableOutro().empty());
}

TEST_CASE_METHOD(AsyncMediaFixture, "a video intro ends at once when OBS gives up on its file", "[obs][sequence][air]")
{
	registerFade();
	AirSetup setup;
	AirSettings air;
	air.intro = {AirMediaKind::Video, fileIn(setup.folder, "intro.mp4")};
	std::ofstream(air.intro.path) << kUnopenedFile;
	setAir(*setup.sequence, air);
	const OBSSourceAutoRelease source = obs_source_get_ref(setup.sequence->air().partSource(AirPhase::Intro));
	REQUIRE(source);
	const auto start = std::chrono::steady_clock::now();
	SECTION("once it started")
	{
		setup.putOnAir();
		REQUIRE(runUntil([&] { return AsyncMedia::of(source).starts() == 1; }));
		REQUIRE(AsyncMedia::of(source).finish());
	}
	SECTION("before it started")
	{
		const TicksHeld held;
		setup.putOnAir();
		REQUIRE(AsyncMedia::of(source).starts() == 0);
		obs_source_media_ended(source);
		CHECK(setup.phase() == AirPhase::Intro);
	}
	REQUIRE(runUntil([&] { return setup.phase() != AirPhase::Intro; }));
	CHECK(std::chrono::steady_clock::now() - start < 2500ms);
	CHECK(setup.sequence->air().unplayableIntro() == air.intro.path);
	// The end counts once, so the replay stays.
	CHECK(holdsFor(500ms, [&] { return setup.phase() == AirPhase::Source; }));
}

TEST_CASE_METHOD(AsyncMediaFixture, "a video intro that cannot be opened again stays off air", "[obs][sequence][air]")
{
	registerFade();
	AirSetup setup;
	AirSettings air;
	air.intro = {AirMediaKind::Video, fileIn(setup.folder, "intro.mp4")};
	std::ofstream(air.intro.path) << tapeloop::test::kBrokenFile;
	setAir(*setup.sequence, air);
	REQUIRE(setup.sequence->air().partSource(AirPhase::Intro));
	waitForPasses(30);

	// OBS finds out within the wait of the press, unless the computer is very busy.
	int leftOut = 0;
	for (int replay = 0; replay < 5; ++replay) {
		setup.putOnAir();
		if (setup.phase() == AirPhase::Source) {
			++leftOut;
			CHECK(shownName() == "Tapeloop replay");
		}
		CHECK(runUntil([&] { return setup.phase() == AirPhase::Source; }));
		CHECK(setup.sequence->air().unplayableIntro() == air.intro.path);
		setup.sequence->programWentBlack();
	}
	CHECK(leftOut > 0);
}

TEST_CASE_METHOD(AsyncMediaFixture, "a replay whose outro OBS gives up on goes back without it", "[obs][sequence][air]")
{
	registerFade();
	AirSetup setup({}, 60s);
	AirSettings air;
	air.outro = {AirMediaKind::Video, fileIn(setup.folder, "outro.mp4")};
	air.back.duration = 20000ms;
	std::ofstream(air.outro.path) << kUnopenedFile;
	setAir(*setup.sequence, air);
	const OBSSourceAutoRelease source = obs_source_get_ref(setup.sequence->air().partSource(AirPhase::Outro));
	REQUIRE(source);
	AsyncMedia &outro = AsyncMedia::of(source);
	const tapeloop::test::LogCounter logged("could not be played");
	setup.putOnAir();
	SECTION("before it is asked for")
	{
		// As with a file deleted once it was found.
		REQUIRE(std::filesystem::remove(air.outro.path));
		REQUIRE(outro.finish());
		setup.sequence->takeOffAir();
		CHECK(outro.starts() == 0);
	}
	SECTION("while the replay waits for it")
	{
		setup.sequence->takeOffAir();
		CHECK(setup.phase() == AirPhase::Outro);
		CHECK(setup.sequence->air().outroPending());
		REQUIRE(outro.finish());
		REQUIRE(runUntil([&] { return setup.phase() != AirPhase::Outro; }));
	}
	// Its last picture goes out with the way back.
	CHECK(setup.phase() == AirPhase::Live);
	CHECK(setup.leaving());
	CHECK(channelName() == "Tapeloop out");
	CHECK(setup.sequence->player()->state().loaded);
	CHECK(setup.sequence->air().unplayableOutro() == air.outro.path);
	CHECK(logged.lines == 1);
	CHECK(holdsFor(300ms, [&] { return setup.leaving() && setup.phase() == AirPhase::Live; }));
}

TEST_CASE_METHOD(AsyncMediaFixture, "an outro of sound alone is not waited for", "[obs][sequence][air]")
{
	registerFade();
	AirSetup setup({}, kOutroWait);
	AirSettings air;
	air.outro = {AirMediaKind::Video, fileIn(setup.folder, "outro.mp4")};
	const auto outroHolds = [&](const char *held) {
		std::ofstream(air.outro.path) << held;
	};
	OBSSourceAutoRelease source;
	const auto putOnAir = [&] {
		setup.putOnAir();
		source = obs_source_get_ref(setup.sequence->air().partSource(AirPhase::Outro));
		REQUIRE(source);
	};
	const auto pending = [&] {
		return setup.sequence->air().outroPending();
	};
	const auto opened = [&] {
		return runUntil([&] { return !AsyncMedia::of(source).playing(); });
	};
	const auto playOut = [&](bool held) {
		AsyncMedia &outro = AsyncMedia::of(source);
		REQUIRE(opened());
		const int before = outro.starts();
		setup.sequence->takeOffAir();
		CHECK(setup.phase() == AirPhase::Outro);
		CHECK(pending() == held);
		CHECK(shownName() == (held ? "Tapeloop replay" : "Tapeloop outro"));
		REQUIRE(runUntil([&] { return !pending() && outro.starts() == before + (held ? 2 : 1); }));
		CHECK(holdsFor(200ms, [&] { return setup.phase() == AirPhase::Outro; }));
		REQUIRE(outro.finish());
		REQUIRE(runUntil([&] { return !setup.sequence->air().onAir(); }));
	};
	const tapeloop::test::LogCounter logged("could not be played");
	SECTION("from the first replay on")
	{
		outroHolds(tapeloop::test::kTracklessFile);
		setAir(*setup.sequence, air);
		for (int replay = 0; replay < 3; ++replay) {
			putOnAir();
			playOut(false);
			CHECK(setup.sequence->air().unplayableOutro().empty());
		}
		CHECK(logged.lines == 0);

		// Another file in its place, with pictures, is opened for the next replay.
		outroHolds("pictures");
		putOnAir();
		REQUIRE(opened());
		setup.sequence->takeOffAir();
		CHECK(pending());
	}
	SECTION("unlike one still opening, which says of no frames")
	{
		outroHolds(kUnopenedFile);
		setAir(*setup.sequence, air);
		putOnAir();
		setup.sequence->takeOffAir();
		CHECK(pending());
	}
	SECTION("unlike one whose pictures cannot be decoded, which stays named")
	{
		outroHolds("pictures");
		setAir(*setup.sequence, air);
		for (int replay = 1; replay <= 2; ++replay) {
			putOnAir();
			playOut(true);
			CHECK(setup.sequence->air().unplayableOutro() == air.outro.path);
			CHECK(logged.lines == replay);
		}
	}
}

TEST_CASE_METHOD(AsyncMediaFixture, "a video outro is heard on time each time it is shown", "[obs][sequence][air]")
{
	CompositionSetup setup;
	AirComposition &air = *setup.air;
	air.prepare();
	for (int play = 1; play <= 2; ++play) {
		CAPTURE(play);
		// Longer before the second, or sound taken for the first play's would be early, and
		// that does not show.
		std::this_thread::sleep_for(play * 800ms);
		air.show(AirPhase::Outro);
		REQUIRE(waitFor([&] { return setup.outro().starts() == play; }, 10s));

		// libobs puts it right after a second or so, so the end is too late to look.
		bool heard = false;
		int64_t late = 0;
		const bool onTime = holdsFor(300ms, [&] {
			if (const uint64_t next = obs_source_get_audio_timestamp(setup.source)) {
				heard = true;
				late = std::max(late, static_cast<int64_t>(os_gettime_ns() - next));
			}
			return late < 400'000'000;
		});
		CAPTURE(late);
		CHECK(onTime);
		CHECK(heard);

		REQUIRE(setup.outro().finish());
		air.cut();
	}
}

TEST_CASE_METHOD(AsyncMediaFixture, "a video intro cut short is heard on time when it is shown again",
		 "[obs][sequence][air]")
{
	CompositionSetup setup;
	AirComposition &air = *setup.air;
	AirSettings settings;
	settings.intro = {AirMediaKind::Video, fileIn(setup.folder, "intro.mp4")};
	settings.back.duration = 20000ms;
	air.setSettings(settings);
	REQUIRE(waitFor(
		[&] {
			air.takeLooks();
			return air.hasIntro();
		},
		10s));
	const OBSSourceAutoRelease source = obs_source_get_ref(air.partSource(AirPhase::Intro));
	REQUIRE(source);
	const AsyncMedia &intro = AsyncMedia::of(source);
	// Soon after it was made: libobs matches the clocks by itself over a jump of 2 s.
	air.show(AirPhase::Intro);
	REQUIRE(waitFor([&] { return intro.starts() == 1; }, 10s));
	waitForPasses(5);
	SECTION("off air")
	{
		air.cut();
	}
	SECTION("in the way back of the replay after it")
	{
		air.show(AirPhase::Source);
		REQUIRE(air.leave());
	}
	std::this_thread::sleep_for(1200ms);
	air.show(AirPhase::Intro);
	REQUIRE(waitFor([&] { return intro.starts() >= 2; }, 10s));

	// libobs puts it right after a second or so, so the end is too late to look.
	bool heard = false;
	int64_t late = 0;
	const bool onTime = holdsFor(300ms, [&] {
		if (const uint64_t next = obs_source_get_audio_timestamp(source)) {
			heard = true;
			late = std::max(late, static_cast<int64_t>(os_gettime_ns() - next));
		}
		return late < 400'000'000;
	});
	CAPTURE(late);
	CHECK(onTime);
	CHECK(heard);

	// One still playing goes on by the same clock.
	REQUIRE(air.leave());
	waitForPasses(2);
	REQUIRE(obs_source_get_audio_timestamp(source) != 0);
	air.show(AirPhase::Intro);
	CHECK(obs_source_get_audio_timestamp(source) != 0);
}

TEST_CASE_METHOD(AsyncMediaFixture, "an intro stays on air until the video outro after it has a frame",
		 "[obs][sequence][air]")
{
	CompositionSetup setup;
	AirComposition &air = *setup.air;
	air.prepare();
	air.show(AirPhase::Intro);
	air.show(AirPhase::Outro);
	// Asked for again, it waits all the same.
	air.show(AirPhase::Outro);
	CHECK(air.outroPending());
	CHECK(air.shown() == AirPhase::Intro);
	REQUIRE(runUntil([&] { return setup.outro().starts() >= 1; }));
	CHECK(shownName() == "Tapeloop intro");
	REQUIRE(setup.outro().give(kFirstColor));
	REQUIRE(runUntil([&] { return !air.outroPending(); }));
	CHECK(air.shown() == AirPhase::Outro);
	CHECK(shownName() == "Tapeloop outro");
	CHECK(setup.listener.outros == 1);
	CHECK(setup.outro().starts() == 1);
}

TEST_CASE_METHOD(AsyncMediaFixture, "a video outro smaller than the replay fills the program from its first pass",
		 "[obs][sequence][air]")
{
	CompositionSetup setup(60s, tapeloop::test::kMediaStandInId);
	AsyncMedia &replay = AsyncMedia::of(setup.replay);
	AirComposition &air = *setup.air;
	air.prepare();
	Passes passes(Passes::Corner::BottomRight);
	// The UI thread gets its turn ahead of the channels, and again once they are drawn.
	const auto pass = [&] {
		std::string drawn = passes.next([] {}, [] { UiTasks::run(); });
		UiTasks::run();
		return drawn;
	};

	air.show(AirPhase::Source);
	std::string drawn;
	for (int i = 0; i < 300 && drawn != kReplay; ++i) {
		drawn = pass();
		replay.give(0xffffffff);
	}
	REQUIRE(drawn == kReplay);
	air.show(AirPhase::Outro);
	for (int i = 0; i < 3; ++i) {
		CHECK(pass() == kReplay);
	}
	REQUIRE(air.outroPending());

	// At the replay's scale it would cover the top left quarter alone.
	REQUIRE(setup.outro().give(kFirstColor, {32, 18}));
	std::vector<std::string> cut;
	for (int i = 0; i < 6; ++i) {
		cut.push_back(pass());
	}
	CAPTURE(cut);
	const auto first = std::find(cut.begin(), cut.end(), kFirstFrame);
	CHECK(first != cut.end());
	CHECK(std::all_of(cut.begin(), first, [](const std::string &name) { return name == kReplay; }));
	CHECK(std::all_of(first, cut.end(), [](const std::string &name) { return name == kFirstFrame; }));
}

TEST_CASE_METHOD(AsyncMediaFixture, "a video outro stopped and started in the same tick plays to its new end",
		 "[obs][sequence][air]")
{
	CompositionSetup setup;
	AirComposition &air = *setup.air;
	AsyncMedia &outro = setup.outro();
	air.prepare();
	Passes passes;
	const auto pass = [&] {
		passes.next([] {});
		UiTasks::run();
	};
	air.show(AirPhase::Outro);
	pass();
	REQUIRE(outro.starts() == 1);
	REQUIRE(outro.give(kFirstColor));
	pass();
	REQUIRE(obs_source_get_width(setup.source) != 0);

	// A skip, and another replay put on air and taken off again.
	REQUIRE(air.leave());
	air.show(AirPhase::Source);
	air.show(AirPhase::Outro);
	pass();
	CHECK(outro.stops() == 1);
	CHECK(outro.starts() == 2);
	// What it had of the play before is not what it waits for.
	pass();
	CHECK(air.outroPending());
	CHECK(air.shown() == AirPhase::Source);

	// Nor does the end of that play shorten the wait.
	REQUIRE(outro.finishStopped());
	const auto until = std::chrono::steady_clock::now() + 600ms;
	while (std::chrono::steady_clock::now() < until) {
		pass();
	}
	CHECK(air.outroPending());
	CHECK(setup.listener.ends == 0);

	REQUIRE(outro.give(kLastColor));
	pass();
	pass();
	CHECK_FALSE(air.outroPending());
	CHECK(shownName() == "Tapeloop outro");
	CHECK(setup.listener.outros == 1);
	CHECK(setup.listener.ends == 0);
	REQUIRE(outro.finish());
	pass();
	pass();
	CHECK(setup.listener.ends == 1);
}

TEST_CASE_METHOD(AsyncMediaFixture, "a video outro that ended with no picture leaves the next to play whole",
		 "[obs][sequence][air]")
{
	CompositionSetup setup;
	AirComposition &air = *setup.air;
	AsyncMedia &outro = setup.outro();
	// Its time stands still through each play.
	outro.setFrameTime(60'000);
	air.prepare();
	Passes passes;
	const auto pass = [&] {
		passes.next([] {});
		UiTasks::run();
	};
	const auto passToEnd = [&](std::chrono::milliseconds limit) {
		const int ends = setup.listener.ends;
		const auto until = std::chrono::steady_clock::now() + limit;
		while (setup.listener.ends == ends && std::chrono::steady_clock::now() < until) {
			pass();
		}
		return setup.listener.ends > ends;
	};
	air.show(AirPhase::Outro);
	pass();
	REQUIRE(outro.starts() == 1);
	REQUIRE(outro.finish());
	REQUIRE(passToEnd(4s));

	// Slower to its first frame than that one took to end.
	air.cut();
	pass();
	air.show(AirPhase::Outro);
	pass();
	REQUIRE(outro.starts() == 2);
	CHECK_FALSE(passToEnd(600ms));
	REQUIRE(outro.give(kFirstColor));
	pass();
	REQUIRE(obs_source_get_width(setup.source) != 0);

	// Stopped and started in the same tick, it says the end of that stop.
	air.cut();
	air.show(AirPhase::Outro);
	pass();
	REQUIRE(outro.starts() == 3);
	CHECK_FALSE(passToEnd(600ms));
	REQUIRE(outro.finishStopped());
	for (int i = 0; i < 4; ++i) {
		pass();
	}
	CHECK(setup.listener.ends == 1);
	REQUIRE(outro.give(kLastColor));
	CHECK_FALSE(passToEnd(600ms));
	REQUIRE(outro.finish());
	CHECK(passToEnd(4s));
}

TEST_CASE_METHOD(AsyncMediaFixture, "a video outro of a single frame shows before it ends", "[obs][sequence][air]")
{
	CompositionSetup setup;
	AirComposition &air = *setup.air;
	AsyncMedia &outro = setup.outro();
	outro.setLength(GENERATE(0, 40));
	air.prepare();
	Passes passes;
	const auto pass = [&] {
		passes.next([] {});
		UiTasks::run();
	};
	for (int play = 1; play <= 2; ++play) {
		CAPTURE(play);
		air.show(AirPhase::Source);
		air.show(AirPhase::Outro);
		pass();
		REQUIRE(outro.starts() == play);
		// Before OBS looks again.
		REQUIRE(outro.give(kFirstColor));
		REQUIRE(outro.finish());
		for (int i = 0; i < 3 && air.outroPending(); ++i) {
			pass();
		}
		CHECK_FALSE(air.outroPending());
		CHECK(shownName() == "Tapeloop outro");
		CHECK(setup.listener.outros == play);
		CHECK(setup.listener.ends == play - 1);
		if (play == 1) {
			// OBS had no size for it yet as it ended.
			const auto limit = std::chrono::steady_clock::now() + 4s;
			while (setup.listener.ends == 0 && std::chrono::steady_clock::now() < limit) {
				pass();
			}
			CHECK(setup.listener.ends == 1);
		} else {
			pass();
			CHECK(setup.listener.ends == 2);
		}
		air.cut();
		pass();
	}
}

TEST_CASE_METHOD(AsyncMediaFixture, "a video outro over before it said it started gives way", "[obs][sequence][air]")
{
	CompositionSetup setup(100ms);
	AirComposition &air = *setup.air;
	setup.outro().endBeforeStarted(GENERATE(false, true));
	air.prepare();
	SECTION("shown at once") {}
	SECTION("shown after the replay")
	{
		air.show(AirPhase::Source);
	}
	air.show(AirPhase::Outro);
	const auto start = std::chrono::steady_clock::now();
	CHECK(runUntil([&] { return setup.listener.ends == 1; }));
	CHECK(std::chrono::steady_clock::now() - start < 5000ms);
}

TEST_CASE_METHOD(AsyncMediaFixture, "a video outro without a length plays whole with its frames far apart",
		 "[obs][sequence][air]")
{
	CompositionSetup setup;
	AirComposition &air = *setup.air;
	AsyncMedia &outro = setup.outro();
	outro.setFrameTime(5000);
	air.prepare();
	air.show(AirPhase::Outro);
	REQUIRE(runUntil([&] { return outro.starts() == 1; }));
	REQUIRE(outro.give(kFirstColor));
	CHECK(holdsFor(3500ms, [&] { return setup.listener.ends == 0; }));
	REQUIRE(outro.finish());
	CHECK(runUntil([&] { return setup.listener.ends == 1; }));
}

TEST_CASE_METHOD(ObsFixture, "a transition to another scene leaves a replay on air", "[obs][sequence][air]")
{
	registerFade();
	ProgramSetup setup;
	const OBSSourceAutoRelease other = obs_source_create_private(tapeloop::test::kTestPatternId, "Other", nullptr);
	setup.runTo(other);
	setup.checkStillOn();
}

TEST_CASE_METHOD(ObsFixture, "a program with no transition is not black", "[obs][sequence][air]")
{
	registerFade();
	ProgramSetup setup;
	obs_set_output_source(0, setup.scene);
	setup.answer(AirEvent::ProgramTransitionStopped);
	setup.checkStillOn();
	obs_set_output_source(0, nullptr);
	setup.answer(AirEvent::ProgramTransitionStopped);
	setup.checkStillOn();
}

TEST_CASE_METHOD(ObsFixture, "with nothing on air the current replay is cued on the first source it shows",
		 "[obs][sequence][cue]")
{
	registerReplaySource({});
	const UiTasks ui;
	ReplayLibrary library;
	ReplayStore store;
	std::optional<SequencePlayer> sequence(std::in_place, library, store);
	REQUIRE(sequence->player());
	sequence->cueCurrent();
	CHECK(sequence->cuedReplay() == 0);
	CHECK(sequence->replayPlaying() == 0);

	const Captured older(library, {"a", "b"}, 4);
	const Captured newer(library, {"b", "c"}, 4);
	REQUIRE(library.current() == newer.id());
	// The list cues on its own.
	sequence->setEntries({{"c", true}, {"b", true}, {"a", true}});
	REQUIRE(cuedOn(*sequence, newer.id(), "c"));
	CHECK(sequence->replayPlaying() == newer.id());
	uint64_t clip = sequence->player()->state().clip;
	CHECK(holdsFor(200ms, [&] {
		const PlayerState state = sequence->player()->state();
		return state.clip == clip && !state.playing && state.frame == 0 && channelName().empty() &&
		       !sequence->air().onAir();
	}));
	// Asked again with nothing changed, it keeps the clip it has.
	sequence->cueCurrent();
	CHECK(holdsFor(100ms, [&] { return sequence->player()->state().clip == clip; }));

	REQUIRE(sequence->move(0, 1));
	CHECK(cuedOn(*sequence, newer.id(), "b", clip));
	clip = sequence->player()->state().clip;
	REQUIRE(sequence->setShown("b", false));
	CHECK(cuedOn(*sequence, newer.id(), "c", clip));
	clip = sequence->player()->state().clip;

	REQUIRE(library.pick(older.id()));
	sequence->cueCurrent();
	CHECK(cuedOn(*sequence, older.id(), "a", clip));
	clip = sequence->player()->state().clip;
	// With none of its sources shown there is nothing to cue.
	REQUIRE(sequence->setShown("a", false));
	CHECK(sequence->cuedReplay() == 0);
	CHECK(playerUntil(*sequence, [](const PlayerState &state) { return !state.loaded; }));
	REQUIRE(sequence->setShown("b", true));
	CHECK(cuedOn(*sequence, older.id(), "b", clip));
	CHECK(channelName().empty());
	sequence.reset();
	obs_wait_for_destroy_queue();
}

TEST_CASE_METHOD(ObsFixture, "the replay cued goes on air from where its controls left it", "[obs][sequence][cue]")
{
	registerReplaySource({});
	const UiTasks ui;
	ReplayLibrary library;
	ReplayStore store;
	std::optional<SequencePlayer> sequence(std::in_place, library, store);
	REQUIRE(sequence->player());
	tapeloop::obs::ReplayPlayer &player = *sequence->player();
	const Captured captured(library, {"a", "b"}, 120);
	sequence->cueCurrent();
	REQUIRE(cuedOn(*sequence, captured.id(), "a"));
	const uint64_t cued = player.state().clip;

	int32_t rate = 0;
	SECTION("faster")
	{
		player.faster();
		rate = 2000;
	}
	SECTION("in reverse, which goes on forward")
	{
		player.setRate(-500);
		rate = 500;
	}
	player.step(30);
	REQUIRE(playerUntil(*sequence, [&](const PlayerState &state) {
		return state.clip == cued && state.frame == 30 && std::abs(state.rate) == rate && !state.playing;
	}));
	CHECK(sequence->state().phase() == AirPhase::Live);
	CHECK(channelName().empty());

	REQUIRE(sequence->putOnAir(captured.id()));
	CHECK(sequence->state().source() == "a");
	CHECK(sequence->state().rate() == rate);
	CHECK(sequence->cuedReplay() == 0);
	CHECK(sequence->air().onAir());
	REQUIRE(playerUntil(*sequence, [](const PlayerState &state) { return state.playing; }));
	const PlayerState onAir = player.state();
	CHECK(onAir.clip == cued);
	CHECK(onAir.rate == rate);
	CHECK(onAir.frame >= 30);

	// The speed goes on to the next source, as for any other.
	sequence->skip();
	REQUIRE(sequence->state().phase() == AirPhase::Source);
	CHECK(sequence->state().source() == "b");
	REQUIRE(playerUntil(*sequence, [&](const PlayerState &state) { return state.clip > cued && state.playing; }));
	CHECK(player.state().rate == rate);
	sequence.reset();
	obs_wait_for_destroy_queue();
}

TEST_CASE_METHOD(ObsFixture, "a replay other than the one cued goes on air from its start at real time",
		 "[obs][sequence][cue]")
{
	AirSetup setup;
	const Captured other(setup.library, {"a"}, 120);
	setup.sequence->cueCurrent();
	REQUIRE(cuedOn(*setup.sequence, other.id(), "a"));
	tapeloop::obs::ReplayPlayer &player = *setup.sequence->player();
	const uint64_t cued = player.state().clip;
	player.faster();
	player.step(30);
	REQUIRE(playerUntil(*setup.sequence,
			    [&](const PlayerState &state) { return state.rate == 2000 && state.frame == 30; }));

	setup.putOnAir();
	CHECK(setup.sequence->cuedReplay() == 0);
	REQUIRE(playerUntil(*setup.sequence,
			    [&](const PlayerState &state) { return state.clip > cued && state.playing; }));
	const uint64_t onAir = player.state().clip;
	CHECK(player.state().rate == 1000);

	setup.sequence->takeOffAir();
	CHECK(cuedOn(*setup.sequence, other.id(), "a", onAir));
}

TEST_CASE_METHOD(ObsFixture, "the replay cued waits through its intro on the frame it had", "[obs][sequence][cue]")
{
	AirSetup setup;
	AirSettings air;
	air.intro = {AirMediaKind::Image, fileIn(setup.folder, "intro.png"), 20000ms};
	setAir(*setup.sequence, air);
	REQUIRE(setup.sequence->air().hasIntro());
	setup.sequence->cueCurrent();
	REQUIRE(cuedOn(*setup.sequence, setup.captured.id(), "a"));
	tapeloop::obs::ReplayPlayer &player = *setup.sequence->player();
	const uint64_t cued = player.state().clip;
	player.step(30);
	player.play();
	REQUIRE(playerUntil(*setup.sequence,
			    [&](const PlayerState &state) { return state.playing && state.frame > 30; }));

	setup.putOnAir();
	REQUIRE(setup.phase() == AirPhase::Intro);
	REQUIRE(playerUntil(*setup.sequence,
			    [&](const PlayerState &state) { return state.clip == cued && !state.playing; }));
	const size_t held = player.state().frame;
	CHECK(holdsFor(200ms, [&] {
		const PlayerState state = player.state();
		return state.clip == cued && !state.playing && state.frame == held;
	}));

	setup.sequence->skip();
	REQUIRE(setup.phase() == AirPhase::Source);
	CHECK(playerUntil(*setup.sequence, [&](const PlayerState &state) {
		return state.clip == cued && state.playing && state.frame >= held;
	}));
}

TEST_CASE_METHOD(ObsFixture, "a closed sequence unloads the replay cued and cues none until opened",
		 "[obs][sequence][cue]")
{
	AirSetup setup;
	setup.sequence->cueCurrent();
	REQUIRE(cuedOn(*setup.sequence, setup.captured.id(), "a"));
	const uint64_t cued = setup.sequence->player()->state().clip;
	bool destroyed = false;
	SECTION("closed") {}
	SECTION("destroyed")
	{
		destroyed = true;
	}
	if (destroyed) {
		setup.sequence->destroyAir();
	} else {
		setup.sequence->close();
	}
	CHECK(setup.sequence->cuedReplay() == 0);
	CHECK(playerUntil(*setup.sequence, [](const PlayerState &state) { return !state.loaded; }));
	setup.sequence->cueCurrent();
	CHECK(setup.sequence->cuedReplay() == 0);

	setup.sequence->open();
	setup.sequence->cueCurrent();
	if (destroyed) {
		CHECK(setup.sequence->cuedReplay() == 0);
		CHECK(holdsFor(100ms, [&] { return !setup.sequence->player()->state().loaded; }));
	} else {
		CHECK(cuedOn(*setup.sequence, setup.captured.id(), "a", cued));
	}
	CHECK(channelName().empty());
}

TEST_CASE_METHOD(ObsFixture, "a seek made on the dock for one source never moves the next", "[obs][sequence][dock]")
{
	registerReplaySource({});
	const UiTasks ui;
	EventHost host;
	CaptureManager manager(host);
	ReplayLibrary library;
	std::optional<SequencePlayer> sequence(std::in_place, library, manager.store());
	REQUIRE(sequence->player());
	ManagerDockBackend dock(manager, &*sequence);

	const Captured captured(library, {"a", "b"}, 120);
	REQUIRE(sequence->putOnAir(captured.id()));
	REQUIRE(playing(*sequence) == "a");
	const uint64_t first = dock.player().clip;
	{
		const TicksHeld held;
		sequence->skip();
		// The dock still reads the clip of the source before.
		REQUIRE(dock.player().clip == first);
		dock.seekPlayer(5s, first);
	}
	CHECK(sequence->state().source() == "b");
	REQUIRE(playerUntil(*sequence, [&](const PlayerState &state) { return state.clip != first; }));
	CHECK(dock.player().position < 5s);

	dock.seekPlayer(5s, dock.player().clip);
	CHECK(playerUntil(*sequence, [&](const PlayerState &) { return dock.player().position >= 5s; }));

	sequence.reset();
	obs_wait_for_destroy_queue();
}

TEST_CASE_METHOD(ObsFixture, "the buffers share what the cued replay leaves of the budget", "[obs][sequence][cue]")
{
	// Declared before the source, whose decoding thread writes it until it is destroyed.
	std::atomic<int64_t> newest{-1};
	registerReplaySource(
		[&newest](bool) -> std::unique_ptr<PictureDecoder> { return std::make_unique<NewestDecoder>(newest); });
	const UiTasks ui;
	const TempDirectory folder;
	ReplayLibrary library;
	ReplayStore store;
	std::optional<SequencePlayer> sequence(std::in_place, library, store);
	REQUIRE(sequence->player());
	sequence->setEntries({{"a", true}});

	const OBSSourceAutoRelease first = createTestPattern(320, 180, "First");
	const OBSSourceAutoRelease second = createTestPattern(320, 180, "Second");
	EventHost host;
	CaptureManager manager(host);
	const ManagerDockBackend dock(manager, &*sequence);
	tapeloop::BufferSettings settings;
	settings.sources[obs_source_get_uuid(first)].selected = true;
	settings.sources[obs_source_get_uuid(second)].selected = true;
	settings.startWithOutputs = false;
	settings.length = 60s;
	settings.bufferMemoryMiB = 2;
	manager.setSettings(settings);
	REQUIRE(manager.manualStart());
	constexpr uint64_t kBudget = uint64_t{2} << 20;
	REQUIRE(dock.memoryNeeded() > kBudget);

	// What the dock says the buffers may use, once they were found to share all of it but
	// what rounding each share down leaves.
	const auto shared = [&]() -> uint64_t {
		pollReplays(*sequence, manager);
		const uint64_t limits = uint64_t{manager.buffer(obs_source_get_uuid(first))->byteBudget()} +
					manager.buffer(obs_source_get_uuid(second))->byteBudget();
		CHECK(limits <= dock.memoryBudget());
		CHECK(limits + 2 >= dock.memoryBudget());
		return dock.memoryBudget();
	};
	CHECK(shared() == kBudget);

	// Cued with the buffer still holding its GOPs, a replay costs the one it is paused on.
	Gops gops = makeGops(120);
	const uint64_t oneGop = gops.front()->byteSize();
	const Nanoseconds start = gops.front()->startTime();
	const Nanoseconds late = gops[110]->startTime();
	std::optional<tapeloop::ReplayCapture> capture(captureOf(folder.path(), {sourceOf("a", gops)}));
	const uint64_t id = library.addCaptured(*capture, "Broadcast");
	CHECK(shared() == kBudget - oneGop);
	REQUIRE(cuedOn(*sequence, id, "a"));

	// On disk, all of it may end in the read cache, each GOP through a chunk that stays.
	tapeloop::WrittenReplay written = tapeloop::ReplayWriter().write(*capture);
	uint64_t onDisk = 0;
	uint64_t largest = 0;
	for (const tapeloop::StoredGop &gop : written.index.sources.front().gops) {
		onDisk += gop.size;
		largest = std::max(largest, gop.size);
	}
	onDisk += largest;
	REQUIRE(onDisk > kBudget / 4);
	REQUIRE(onDisk < kBudget / 2);
	REQUIRE(library.stored(id, written.manifest, std::move(written.index)));
	capture.reset();
	gops.clear();
	sequence->player()->seek(late);
	REQUIRE(waitFor([&] { return newest.load() >= 110 * tapeloop::test::kGopLength; }, 10s));
	CHECK(runUntil([&] { return shared() == kBudget - onDisk; }));
	// Scrubbing through it moves nothing.
	sequence->player()->holdScrub(ScrubHolder::Hotkeys, ScrubDirection::Backward);
	REQUIRE(playerUntil(*sequence, [&](const PlayerState &state) { return state.scrubbing; }));
	CHECK(shared() == kBudget - onDisk);
	sequence->player()->releaseScrub(ScrubHolder::Hotkeys, ScrubDirection::Backward);
	sequence->player()->seek(start);
	REQUIRE(playerUntil(*sequence, [](const PlayerState &state) { return state.frame == 0; }));
	CHECK(shared() == kBudget - onDisk);

	// It counts for as long as it is loaded: cued, on air and cued again.
	REQUIRE(sequence->setShown("a", false));
	CHECK(shared() == kBudget);
	REQUIRE(sequence->setShown("a", true));
	CHECK(shared() == kBudget - onDisk);

	// A manifest from elsewhere that gives its last GOP a size its segment does not have,
	// which the scan finds whole: that GOP counts for a full cache and a chunk as large, and
	// the buffers keep their half.
	const std::filesystem::path elsewhere = folder.path() / "elsewhere";
	tapeloop::WrittenReplay other =
		tapeloop::ReplayWriter().write(captureOf(elsewhere / "Broadcast", {sourceOf("a", makeGops(2))}));
	other.index.sources.front().gops.back().size = uint64_t{1} << 40;
	std::filesystem::remove(other.manifest);
	tapeloop::File(other.manifest, tapeloop::File::Mode::CreateNew)
		.writeAt(0, tapeloop::encodeManifest(other.index, {}));
	const tapeloop::ReplayScan scan = tapeloop::scanReplays(elsewhere);
	REQUIRE(scan.replays.size() == 1);
	const uint64_t crafted = library.addFound(scan.replays.front());
	REQUIRE(library.pick(crafted));
	CHECK(runUntil([&] { return shared() == kBudget / 2; }));
	REQUIRE(sequence->cuedReplay() == crafted);
	settings.bufferMemoryMiB = 1024;
	manager.setSettings(settings);
	CHECK(dock.memoryBudget() == (uint64_t{1} << 30) - 2 * uint64_t{tapeloop::kDefaultGopCacheBytes});
	settings.bufferMemoryMiB = 2;
	manager.setSettings(settings);
	REQUIRE(library.pick(id));

	REQUIRE(sequence->putOnAir(id));
	CHECK(shared() == kBudget - onDisk);
	CHECK(dock.replayTakesMemory());
	sequence->close();
	CHECK(shared() == kBudget);
	CHECK_FALSE(dock.replayTakesMemory());

	// Whatever playback may hold, the buffers keep half.
	manager.setPlaybackBytes(uint64_t{1} << 40);
	CHECK(dock.memoryBudget() == kBudget / 2);
	CHECK(manager.buffer(obs_source_get_uuid(first))->byteBudget() >= kBudget / 4 - 1);

	manager.manualStop();
	sequence.reset();
	obs_wait_for_destroy_queue();
}

#ifdef __linux__
TEST_CASE_METHOD(ObsFixture, "what a replay may hold is known without a look at its segments", "[obs][sequence][cue]")
{
	registerReplaySource({});
	const UiTasks ui;
	const TempDirectory folder;
	ReplayLibrary library;
	ReplayStore store;
	std::optional<SequencePlayer> sequence(std::in_place, library, store);
	REQUIRE(sequence->player());
	sequence->setEntries({{"a", true}, {"b", true}});
	tapeloop::WrittenReplay written;
	uint64_t id = 0;
	{
		const tapeloop::ReplayCapture capture =
			captureOf(folder.path(), {sourceOf("a", makeGops(120)), sourceOf("b", makeGops(60, 1000))});
		id = library.addCaptured(capture, "Broadcast");
		written = tapeloop::ReplayWriter().write(capture);
	}
	std::vector<std::filesystem::path> segments;
	for (const tapeloop::StoredSource &source : written.index.sources) {
		REQUIRE(source.gops.back().segment == source.gops.front().segment);
		segments.push_back(tapeloop::segmentPath(written.manifest, source, source.gops.front().segment));
	}
	REQUIRE(library.stored(id, written.manifest, std::move(written.index)));

	// On this thread, which in OBS is the one of its whole interface.
	const auto looksIn = [&](const std::function<bool()> &step) {
		const StatCounter counter(segments);
		REQUIRE(step());
		CHECK(sequence->playbackBytes() > 0);
		return counter.count();
	};
	const auto cued = [&](std::string_view source) {
		return cuedOn(*sequence, id, source);
	};
	const auto cue = [&] {
		sequence->cueCurrent();
		return cued("a");
	};
	CHECK(looksIn(cue) == 0);
	REQUIRE(looksIn([&] { return std::filesystem::file_size(segments.back()) > 0; }) == 1);
	const uint64_t held = sequence->playbackBytes();

	CHECK(looksIn([&] { return sequence->putOnAir(id) && playing(*sequence) == "a"; }) == 0);
	const auto skip = [&] {
		sequence->skip();
		return playing(*sequence) == "b";
	};
	CHECK(looksIn(skip) == 0);
	CHECK(sequence->playbackBytes() < held);
	const auto comeBack = [&] {
		sequence->takeOffAir();
		return cued("a");
	};
	CHECK(looksIn(comeBack) == 0);
	CHECK(looksIn([&] { return sequence->setShown("a", false) && cued("b"); }) == 0);
	CHECK(looksIn([&] { return sequence->setShown("a", true) && cued("a"); }) == 0);
	CHECK(sequence->playbackBytes() == held);

	// Segments that are away when the replay is loaded may be back when it is read.
	REQUIRE(sequence->setShown("a", false));
	for (const std::filesystem::path &segment : segments) {
		std::filesystem::rename(segment, segment.string() + ".away");
	}
	REQUIRE(sequence->setShown("a", true));
	CHECK(sequence->cuedSource() == "a");
	CHECK(sequence->playbackBytes() == held);

	sequence.reset();
	obs_wait_for_destroy_queue();
}
#endif

TEST_CASE_METHOD(ObsFixture, "a scene collection that loads cues the current replay", "[obs][sequence][cue]")
{
	EventSetup setup;
	setup.answer(AirEvent::CollectionCleanup);
	setup.checkCut();
	CHECK(setup.sequence->cuedReplay() == 0);
	setup.answer(AirEvent::CollectionChanged);
	CHECK(cuedOn(*setup.sequence, setup.captured.id(), "a"));
	CHECK(channelName().empty());
}
