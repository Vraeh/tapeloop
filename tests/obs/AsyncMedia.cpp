// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "AsyncMedia.hpp"

#include "TestPattern.hpp"

#include <obs-module.h>
#include <util/platform.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <fstream>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace tapeloop::test {
namespace {

constexpr int kOpeningTicks = 5;
constexpr std::chrono::milliseconds kFailingTime{5};
constexpr uint32_t kSoundRate = 48000;
constexpr uint32_t kBlockFrames = 1024;
constexpr uint64_t kBlockTime = uint64_t{kBlockFrames} * 1'000'000'000 / kSoundRate;

std::atomic<int> updatedEarly{0};
// Where the clock that stamps the sound of them all starts.
std::atomic<uint64_t> clockStart{0};

AsyncMedia &self(void *data)
{
	return *static_cast<AsyncMedia *>(data);
}

const char *name(void *) noexcept
{
	return "Tapeloop test media";
}

void defaults(obs_data_t *settings) noexcept
{
	obs_data_set_default_bool(settings, "restart_on_activate", true);
}

void countFrames(void *data, calldata_t *call) noexcept
{
	calldata_set_int(call, "num_frames", self(data).frames());
}

void *create(obs_data_t *settings, obs_source_t *source) noexcept
{
	try {
		auto media = std::make_unique<AsyncMedia>(source);
		media->update(settings);
		proc_handler_add(obs_source_get_proc_handler(source), "void get_nb_frames(out int num_frames)",
				 countFrames, media.get());
		return media.release();
	} catch (...) {
		return nullptr;
	}
}

void destroy(void *data) noexcept
{
	const std::unique_ptr<AsyncMedia> media(static_cast<AsyncMedia *>(data));
}

void update(void *data, obs_data_t *settings) noexcept
{
	self(data).update(settings);
}

void activate(void *data) noexcept
{
	self(data).activate();
}

void deactivate(void *data) noexcept
{
	self(data).deactivate();
}

void restart(void *data) noexcept
{
	self(data).restart();
}

void stop(void *data) noexcept
{
	self(data).stop();
}

void tick(void *data, float) noexcept
{
	self(data).tick();
}

int64_t length(void *data) noexcept
{
	return self(data).length();
}

int64_t time(void *data) noexcept
{
	return self(data).time();
}

} // namespace

AsyncMedia::AsyncMedia(obs_source_t *source) : source_(source), stoppedAt_(os_gettime_ns()), thread_([this] { run(); })
{
}

AsyncMedia::~AsyncMedia()
{
	{
		const std::lock_guard lock(mutex_);
		closing_ = true;
	}
	changed_.notify_all();
	thread_.join();
}

AsyncMedia &AsyncMedia::of(obs_source_t *source)
{
	return *static_cast<AsyncMedia *>(obs_obj_get_data(source));
}

bool AsyncMedia::give(uint32_t color, Size size)
{
	return carryOut(Order::Frame, color, size);
}

bool AsyncMedia::finish()
{
	return carryOut(Order::End, 0, {});
}

bool AsyncMedia::breakOff()
{
	{
		const std::lock_guard lock(mutex_);
		brokenOff_ = playing_;
	}
	return finish();
}

bool AsyncMedia::finishStopped()
{
	return carryOut(Order::StoppedEnd, 0, {});
}

bool AsyncMedia::carryOut(Order order, uint32_t color, Size size)
{
	std::unique_lock lock(mutex_);
	if (order == Order::StoppedEnd ? !stoppedEnd_ : !playing_) {
		return false;
	}
	order_ = order;
	color_ = color;
	size_ = size;
	changed_.notify_all();
	changed_.wait(lock, [this] { return !order_; });
	return true;
}

void AsyncMedia::refuse()
{
	const std::lock_guard lock(mutex_);
	refusing_ = true;
}

void AsyncMedia::endBeforeStarted(bool keepsFrame)
{
	const std::lock_guard lock(mutex_);
	endsFirst_ = true;
	keepsFrame_ = keepsFrame;
}

void AsyncMedia::delayOpening()
{
	const std::lock_guard lock(mutex_);
	opening_ = true;
}

void AsyncMedia::open()
{
	const std::lock_guard lock(mutex_);
	unread_ = false;
	if (std::exchange(opening_, false)) {
		playedFrom_ = os_gettime_ns();
	}
}

void AsyncMedia::setLength(int64_t milliseconds)
{
	const std::lock_guard lock(mutex_);
	length_ = milliseconds;
}

void AsyncMedia::setFrameTime(int64_t milliseconds)
{
	const std::lock_guard lock(mutex_);
	frameTime_ = milliseconds;
}

int AsyncMedia::starts() const
{
	const std::lock_guard lock(mutex_);
	return starts_;
}

int AsyncMedia::stops() const
{
	const std::lock_guard lock(mutex_);
	return stops_;
}

bool AsyncMedia::playing() const
{
	const std::lock_guard lock(mutex_);
	return playing_;
}

int AsyncMedia::earlyUpdates()
{
	return updatedEarly;
}

void AsyncMedia::update(obs_data_t *settings)
{
	restartOnActivate_ = obs_data_get_bool(settings, "restart_on_activate");
	if (std::exchange(made_, true)) {
		if (ticks_ < kOpeningTicks) {
			++updatedEarly;
		}
		return;
	}
	std::string held;
	std::ifstream(obs_data_get_string(settings, "local_file")) >> held;
	if (held == kUnopenedFile || held == kBrokenFile) {
		delayOpening();
	}
	silent_ = held == kSilentFile;
	trackless_ = held == kTracklessFile;
	unread_ = held == kUnopenedFile;
	if (held == kBrokenFile) {
		const std::lock_guard lock(mutex_);
		failing_ = true;
		changed_.notify_all();
	}
	if (!restartOnActivate_) {
		play();
	}
}

void AsyncMedia::activate()
{
	if (restartOnActivate_) {
		obs_source_media_restart(source_);
	}
}

void AsyncMedia::deactivate()
{
	if (restartOnActivate_) {
		const std::lock_guard lock(mutex_);
		if (std::exchange(playing_, false)) {
			stoppedAt_ = os_gettime_ns();
		}
	}
}

void AsyncMedia::restart()
{
	if (obs_source_showing(source_)) {
		start();
	}
}

void AsyncMedia::stop()
{
	{
		const std::lock_guard lock(mutex_);
		if (starts_ > 0 || !playing_) {
			++stops_;
		}
		if (std::exchange(playing_, false)) {
			stoppedAtTick_ = ticks_;
			stoppedAt_ = os_gettime_ns();
		}
		stoppedEnd_ = false;
	}
	obs_source_output_video(source_, nullptr);
}

void AsyncMedia::tick()
{
	++ticks_;
	playSound();
}

int64_t AsyncMedia::length() const
{
	const std::lock_guard lock(mutex_);
	return opening_ ? 0 : length_;
}

int64_t AsyncMedia::time() const
{
	const std::lock_guard lock(mutex_);
	if (opening_) {
		return 0;
	}
	const int64_t played = playing_ ? static_cast<int64_t>((os_gettime_ns() - playedFrom_) / 1'000'000) : 0;
	return (played / frameTime_ + 1) * frameTime_;
}

int64_t AsyncMedia::frames() const
{
	const std::lock_guard lock(mutex_);
	return unread_ || trackless_ ? 0 : 30;
}

void AsyncMedia::start()
{
	{
		const std::lock_guard lock(mutex_);
		if (refusing_) {
			return;
		}
	}
	bool plays = false;
	{
		const std::lock_guard lock(mutex_);
		plays = !brokenOff_;
	}
	if (plays) {
		play();
	} else {
		obs_source_media_started(source_);
	}
	const std::lock_guard lock(mutex_);
	++starts_;
}

void AsyncMedia::play()
{
	obs_source_output_video(source_, nullptr);
	bool over = false;
	bool framed = false;
	{
		const std::lock_guard lock(mutex_);
		if (!std::exchange(playing_, true)) {
			playedFrom_ = os_gettime_ns();
			soundGiven_ = 0;
		}
		stoppedEnd_ = stoppedAtTick_ && (opening_ || *stoppedAtTick_ == ticks_);
		if (endsFirst_) {
			playing_ = false;
			stoppedAt_ = os_gettime_ns();
			over = true;
			framed = keepsFrame_;
		}
	}
	if (framed) {
		output(0xffffffff, {});
	}
	if (over) {
		obs_source_media_ended(source_);
	}
	obs_source_media_started(source_);
	playSound();
}

void AsyncMedia::playSound()
{
	static constexpr std::array<float, kBlockFrames> kSilence{};
	obs_source_audio audio = {};
	audio.data[0] = reinterpret_cast<const uint8_t *>(kSilence.data());
	audio.frames = kBlockFrames;
	audio.speakers = SPEAKERS_MONO;
	audio.format = AUDIO_FORMAT_FLOAT_PLANAR;
	audio.samples_per_sec = kSoundRate;
	while (true) {
		{
			const std::lock_guard lock(mutex_);
			if (!playing_ || opening_ || silent_ || playedFrom_ + soundGiven_ > os_gettime_ns()) {
				return;
			}
			audio.timestamp = stoppedAt_ - clockStart + soundGiven_;
			soundGiven_ += kBlockTime;
		}
		obs_source_output_audio(source_, &audio);
	}
}

void AsyncMedia::run()
{
	std::unique_lock lock(mutex_);
	while (true) {
		changed_.wait(lock, [this] { return order_ || failing_ || closing_; });
		if (closing_) {
			return;
		}
		if (std::exchange(failing_, false)) {
			lock.unlock();
			std::this_thread::sleep_for(kFailingTime);
			obs_source_media_ended(source_);
			lock.lock();
			continue;
		}
		const Order order = *order_;
		const uint32_t color = color_;
		const Size size = size_;
		if (order == Order::End) {
			playing_ = false;
			stoppedAt_ = os_gettime_ns();
		}
		stoppedEnd_ = false;
		lock.unlock();
		if (order == Order::Frame) {
			output(color, size);
		} else {
			obs_source_media_ended(source_);
		}
		lock.lock();
		order_.reset();
		changed_.notify_all();
	}
}

void AsyncMedia::output(uint32_t color, Size size)
{
	std::vector<uint32_t> pixels(size_t{size.width} * size.height, color);
	obs_source_frame frame = {};
	frame.data[0] = reinterpret_cast<uint8_t *>(pixels.data());
	frame.linesize[0] = size.width * sizeof(uint32_t);
	frame.width = size.width;
	frame.height = size.height;
	frame.timestamp = os_gettime_ns();
	frame.format = VIDEO_FORMAT_RGBA;
	frame.full_range = true;
	obs_source_output_video(source_, &frame);
}

void registerAsyncMedia()
{
	updatedEarly = 0;
	clockStart = os_gettime_ns();
	obs_source_info info = {};
	info.id = kMediaStandInId;
	info.type = OBS_SOURCE_TYPE_INPUT;
	info.output_flags = OBS_SOURCE_ASYNC_VIDEO | OBS_SOURCE_AUDIO | OBS_SOURCE_CONTROLLABLE_MEDIA;
	info.get_name = name;
	info.get_defaults = defaults;
	info.create = create;
	info.destroy = destroy;
	info.update = update;
	info.activate = activate;
	info.deactivate = deactivate;
	info.media_restart = restart;
	info.media_stop = stop;
	info.video_tick = tick;
	info.media_get_duration = length;
	info.media_get_time = time;
	obs_register_source(&info);
}

} // namespace tapeloop::test
