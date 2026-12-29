// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "obs/ReplayPlayer.hpp"

#include <obs.h>
#include <util/base.h>
#include <util/platform.h>

#include <algorithm>
#include <cstring>
#include <iterator>
#include <new>
#include <span>
#include <utility>

namespace tapeloop::obs {
namespace {

void sayPaced(FailurePacer &pacer, Nanoseconds now, int level, const char *what, const char *reason) noexcept
{
	const std::optional<uint64_t> unsaid = pacer.fail(now);
	if (!unsaid) {
		return;
	}
	if (*unsaid == 0) {
		blog(level, "[tapeloop] %s: %s", what, reason);
	} else {
		blog(level, "[tapeloop] %s: %s. Reading replays failed %llu more times since this was last said", what,
		     reason, static_cast<unsigned long long>(*unsaid));
	}
}

void sayUnread(FailurePacer &pacer, Nanoseconds now, const GopRead &read) noexcept
{
	sayPaced(pacer, now, LOG_WARNING,
		 read.failure == GopFailure::Damaged
			 ? "Part of a replay is damaged, so its pictures do not show"
			 : "Part of a replay cannot be read, so its pictures do not show until it can",
		 read.reason);
}

// Plays a clip held elsewhere as well, and says why when a GOP of it cannot be read.
class SharedGops final : public GopSource {
public:
	// The pacers outlive it.
	SharedGops(std::shared_ptr<GopSource> gops, FailurePacer &damaged, FailurePacer &unavailable,
		   Nanoseconds (*clock)() noexcept) noexcept
		: gops_(std::move(gops)),
		  damaged_(damaged),
		  unavailable_(unavailable),
		  clock_(clock)
	{
	}

	size_t gopCount() const noexcept override { return gops_->gopCount(); }
	size_t packetCount(size_t gop) const noexcept override { return gops_->packetCount(gop); }
	FrameLocation locate(Nanoseconds t) const noexcept override { return gops_->locate(t); }
	std::vector<Nanoseconds> frameTimes() const override { return gops_->frameTimes(); }
	GopRead read(size_t gop) noexcept override
	{
		GopRead read = gops_->read(gop);
		if (!read) {
			sayUnread(read.failure == GopFailure::Damaged ? damaged_ : unavailable_, clock_(), read);
		}
		return read;
	}
	bool inMemory(size_t gop) const noexcept override { return gops_->inMemory(gop); }
	// The filler tells why one failed.
	AudioRead readAudio(Nanoseconds from, Nanoseconds to) noexcept override { return gops_->readAudio(from, to); }

private:
	std::shared_ptr<GopSource> gops_;
	FailurePacer &damaged_;
	FailurePacer &unavailable_;
	Nanoseconds (*clock_)() noexcept;
};

int32_t nextPreset(int32_t rate, bool up) noexcept
{
	const int32_t speed = rate < 0 ? -rate : rate;
	int32_t next = speed;
	if (up) {
		const auto above = std::upper_bound(kSpeedPresets.begin(), kSpeedPresets.end(), speed);
		if (above != kSpeedPresets.end()) {
			next = *above;
		}
	} else {
		const auto below = std::lower_bound(kSpeedPresets.begin(), kSpeedPresets.end(), speed);
		if (below != kSpeedPresets.begin()) {
			next = *std::prev(below);
		}
	}
	return rate < 0 ? -next : next;
}

// A scrub hold as the value of a command: the holder in the second bit, the direction in
// the first.
static_assert(kScrubHolders == 2 && kScrubDirections == 2);
int64_t scrubHoldValue(ScrubHolder holder, ScrubDirection direction) noexcept
{
	return (holder == ScrubHolder::Dock ? 2 : 0) + (direction == ScrubDirection::Forward ? 1 : 0);
}

ScrubHolder scrubHolderOf(int64_t value) noexcept
{
	return (value & 2) != 0 ? ScrubHolder::Dock : ScrubHolder::Hotkeys;
}

ScrubDirection scrubDirectionOf(int64_t value) noexcept
{
	return (value & 1) != 0 ? ScrubDirection::Forward : ScrubDirection::Backward;
}

} // namespace

ReplayPlayer::ReplayPlayer(DecoderFactory decoders, PlayerMemory memory, GpuPictures *gpu,
			   Nanoseconds (*clock)() noexcept, AudioDecoderFactory audioDecoders)
	: decoders_(std::move(decoders)),
	  audioDecoders_(std::move(audioDecoders)),
	  memory_(memory),
	  gpu_(gpu),
	  clock_(clock),
	  neverOnGpu_(gpu ? gpu->refusal() : DecodeFallback::None),
	  framesIn_(gpu ? memory.onGpu : FrameMemory::System)
{
}

ReplayPlayer::~ReplayPlayer()
{
	stop();
}

bool ReplayPlayer::start() noexcept
{
	{
		const std::lock_guard lock(mutex_);
		if (stopping_) {
			return false;
		}
	}
	if (thread_.joinable()) {
		return true;
	}
	try {
		thread_ = std::thread([this] { decodeLoop(); });
	} catch (...) {
		return false;
	}
	return true;
}

void ReplayPlayer::stop() noexcept
{
	{
		const std::lock_guard lock(mutex_);
		stopping_ = true;
	}
	wake_.notify_all();
	if (thread_.joinable()) {
		thread_.join();
	}
}

uint64_t ReplayPlayer::load(std::unique_ptr<GopSource> gops, UntilReady untilReady) noexcept
{
	std::vector<Nanoseconds> times;
	try {
		if (gops) {
			times = gops->frameTimes();
		}
	} catch (...) {
		return 0;
	}
	// In the playhead's order, so that the frame count is the playhead's.
	std::sort(times.begin(), times.end());
	times.erase(std::unique(times.begin(), times.end()), times.end());
	const bool holds = untilReady == UntilReady::HoldPicture && !times.empty();
	const bool mayHaveAudio = !gops || gops->mayHaveAudio();

	// A clip no tick or decoder took yet goes once the lock is released.
	std::unique_ptr<GopSource> superseded;
	uint64_t clip = 0;
	{
		const std::lock_guard lock(mutex_);
		clip = ++loads_;
		timesPending_ = true;
		loadAt_ = commandCount_;
		pendingTimes_.swap(times);
		pendingAudio_ = mayHaveAudio;
		if (!holds) {
			pendingOldest_ = clip;
		}
		gopsPending_ = true;
		superseded = std::exchange(pendingGops_, std::move(gops));
		loadedCacheMiB_ = cacheMiB_;
		++requests_;
		ahead_.load({});
	}
	wake_.notify_one();
	return clip;
}

void ReplayPlayer::setCacheSize(int64_t mib) noexcept
{
	const std::lock_guard lock(mutex_);
	cacheMiB_ = mib;
}

DecodedCacheBounds ReplayPlayer::cacheBounds() const noexcept
{
	return decodedCacheBounds(framesIn_, memory_.sizes);
}

void ReplayPlayer::play() noexcept
{
	command(Control::Play, 0);
}

void ReplayPlayer::pause() noexcept
{
	command(Control::Pause, 0);
}

void ReplayPlayer::togglePause() noexcept
{
	command(Control::TogglePause, 0);
}

void ReplayPlayer::setRate(int32_t rate) noexcept
{
	command(Control::Rate, rate);
}

void ReplayPlayer::faster() noexcept
{
	command(Control::Faster, 0);
}

void ReplayPlayer::slower() noexcept
{
	command(Control::Slower, 0);
}

void ReplayPlayer::normalSpeed() noexcept
{
	command(Control::NormalSpeed, 0);
}

void ReplayPlayer::reverse() noexcept
{
	command(Control::Reverse, 0);
}

void ReplayPlayer::step(int frames) noexcept
{
	command(Control::Step, frames);
}

void ReplayPlayer::seek(Nanoseconds time) noexcept
{
	command(Control::Seek, time.count());
}

void ReplayPlayer::seekFromStart(Nanoseconds offset, std::optional<uint64_t> clip) noexcept
{
	command(Control::SeekFromStart, offset.count(), clip);
}

void ReplayPlayer::holdScrub(ScrubHolder holder, ScrubDirection direction) noexcept
{
	command(Control::HoldScrub, scrubHoldValue(holder, direction));
}

void ReplayPlayer::releaseScrub(ScrubHolder holder, ScrubDirection direction) noexcept
{
	command(Control::ReleaseScrub, scrubHoldValue(holder, direction));
}

void ReplayPlayer::command(Control control, int64_t value, std::optional<uint64_t> clip) noexcept
{
	std::optional<uint64_t> unsaid;
	{
		const std::lock_guard lock(mutex_);
		if (clip && *clip != loads_) {
			return;
		}
		// Of the seeks given one after another only the last one counts, so it takes the
		// place of the one before: dragging a slider while OBS does not tick then leaves
		// room for the controls that follow. One given before a load is of another clip.
		const bool loadedLast = timesPending_ && loadAt_ == commandCount_;
		if (control == Control::SeekFromStart && commandCount_ > 0 && !loadedLast &&
		    commands_[commandCount_ - 1].control == Control::SeekFromStart) {
			--commandCount_;
		}
		bool taken = commandCount_ < kMaxCommands;
		if (!taken && control == Control::ReleaseScrub) {
			// No hold is taken past the limit, so a second release of the same one there
			// lets go of nothing, and the room fits one of each.
			const auto late = std::span(commands_).subspan(kMaxCommands, commandCount_ - kMaxCommands);
			if (std::any_of(late.begin(), late.end(),
					[value](const Command &release) { return release.value == value; })) {
				return;
			}
			taken = true;
		}
		if (taken) {
			commands_[commandCount_++] = {control, value};
			apply(ahead_, {control, value});
			return;
		}
		unsaid = drops_.fail(Nanoseconds{static_cast<int64_t>(os_gettime_ns())});
	}
	// Outside the lock, which the graphics thread takes: OBS writes the line to a file.
	if (!unsaid) {
		return;
	}
	if (*unsaid == 0) {
		blog(LOG_WARNING,
		     "[tapeloop] A replay player ignored a control: %zu were already waiting for OBS's next frame",
		     kMaxCommands);
	} else {
		blog(LOG_WARNING,
		     "[tapeloop] A replay player ignored a control: %zu were already waiting for OBS's next frame, "
		     "as they were %llu more times since this was last said",
		     kMaxCommands, static_cast<unsigned long long>(*unsaid));
	}
}

void ReplayPlayer::apply(Playhead &playhead, const Command &command) noexcept
{
	switch (command.control) {
	case Control::Play:
		playhead.play();
		break;
	case Control::Pause:
		playhead.pause();
		break;
	case Control::TogglePause:
		playhead.togglePause();
		break;
	case Control::Rate:
		playhead.setRate(static_cast<int32_t>(command.value));
		break;
	case Control::Faster:
		playhead.setRate(nextPreset(playhead.rate(), true));
		break;
	case Control::Slower:
		playhead.setRate(nextPreset(playhead.rate(), false));
		break;
	case Control::NormalSpeed:
		playhead.setRate(playhead.rate() < 0 ? -1000 : 1000);
		break;
	case Control::Reverse:
		playhead.reverse();
		break;
	case Control::Step:
		playhead.step(static_cast<int>(command.value));
		break;
	case Control::Seek:
		playhead.seek(Nanoseconds{command.value});
		break;
	case Control::SeekFromStart:
		playhead.seek(saturatingAdd(playhead.firstTime(), Nanoseconds{command.value}));
		break;
	case Control::HoldScrub:
		playhead.holdScrub(scrubHolderOf(command.value), scrubDirectionOf(command.value));
		break;
	case Control::ReleaseScrub:
		playhead.releaseScrub(scrubHolderOf(command.value), scrubDirectionOf(command.value));
		break;
	}
}

void ReplayPlayer::startAudio(float gain, bool slowMotion) noexcept
{
	const std::lock_guard lock(mutex_);
	airing_ = {true, slowMotion, gain};
}

void ReplayPlayer::setAudioGain(float gain) noexcept
{
	const std::lock_guard lock(mutex_);
	airing_.gain = gain;
}

void ReplayPlayer::stopAudio() noexcept
{
	const std::lock_guard lock(mutex_);
	airing_.withAudio = false;
}

std::optional<Nanoseconds> ReplayPlayer::audioEnd() const noexcept
{
	const std::lock_guard lock(mutex_);
	return airing_.withAudio || audioWasOn_ ? std::nullopt : std::optional{audioEnd_};
}

bool ReplayPlayer::resetAudio(uint32_t outputRate) noexcept
{
	try {
		AudioTimelineConfig config;
		config.outputRate = outputRate;
		timeline_ = AudioTimeline(config);
	} catch (...) {
		return false;
	}
	return true;
}

void ReplayPlayer::tick(Nanoseconds elapsed, const AudioOutput *output) noexcept
{
	size_t count = 0;
	std::optional<size_t> loadAt;
	uint64_t loaded = 0;
	uint64_t oldest = 0;
	bool mayHaveAudio = true;
	Airing airing;
	{
		const std::lock_guard lock(mutex_);
		airing = airing_;
		// Before the first push, which audioEnd() may be asked during.
		audioWasOn_ = audioWasOn_ || airing.withAudio;
		count = commandCount_;
		std::copy_n(commands_.begin(), count, applying_.begin());
		commandCount_ = 0;
		if (timesPending_) {
			timesPending_ = false;
			loadAt = loadAt_;
			loadingTimes_.swap(pendingTimes_);
			loaded = loads_;
			oldest = pendingOldest_;
			mayHaveAudio = pendingAudio_;
		}
	}

	// The playhead moves before the controls apply, so that a step or a seek lands
	// where it was asked and is on screen at once.
	const bool playingForward = playhead_.playing() && !playhead_.scrubbing() && playhead_.rate() > 0;
	playhead_.advance(elapsed);
	// Playing stops by itself only at an end of the clip.
	if (playingForward && !playhead_.playing()) {
		ended_ = true;
	}
	for (size_t i = 0; i <= count; ++i) {
		if (loadAt == i) {
			frames_ = loadingTimes_.size();
			// Moving the times into the playhead leaves loadingTimes_ empty for the next
			// swap.
			playhead_.load(std::move(loadingTimes_));
			clip_ = loaded;
			mayHaveAudio_ = mayHaveAudio;
			missingSince_.reset();
			ended_ = false;
		}
		if (i < count) {
			apply(playhead_, applying_[i]);
		}
	}

	if (playhead_.playing() || playhead_.scrubbing() || !playhead_.atEnd()) {
		ended_ = false;
	}

	std::optional<Wanted> wanted;
	if (!playhead_.empty()) {
		// Paused, the direction is the one play would take, for the decoder to prepare.
		const int32_t rate = playhead_.effectiveRate() != 0 ? playhead_.effectiveRate() : playhead_.rate();
		wanted = Wanted{clip_, playhead_.displayedFrame(), playhead_.position(),
				rate < 0 ? PlayDirection::Backward : PlayDirection::Forward};
	}
	bool gpuSizeWaits = false;
	uint32_t waitingWidth = 0;
	uint32_t waitingHeight = 0;
	{
		const std::lock_guard lock(picturesMutex_);
		gpuSizeWaits = gpuSizeWaits_;
		const Copy &waiting = copies_[ready_];
		if (fresh_ && waiting.clip == clip_) {
			waitingWidth = waiting.onGpu ? gpuWidth_ : waiting.picture.width;
			waitingHeight = waiting.onGpu ? gpuHeight_ : waiting.picture.height;
		}
	}
	const bool post = wanted && !(posted_ && posted_->clip == wanted->clip && posted_->frame == wanted->frame &&
				      posted_->direction == wanted->direction);
	{
		const std::lock_guard lock(mutex_);
		if (post) {
			wanted_ = wanted;
			++requests_;
		}
		state_.loaded = !playhead_.empty();
		state_.playing = playhead_.playing();
		state_.scrubbing = playhead_.scrubbing();
		state_.rate = playhead_.rate();
		state_.position = playhead_.position();
		state_.start = playhead_.firstTime();
		state_.end = playhead_.lastTime();
		state_.frame = playhead_.displayedFrame();
		state_.frames = frames_;
		state_.clip = clip_;
		state_.ended = ended_;
		if (loadAt) {
			oldest_ = oldest;
			state_.drawn.reset();
		}
		if (state_.width == 0) {
			state_.width = waitingWidth;
			state_.height = waitingHeight;
		}
	}
	if (post) {
		posted_ = wanted;
		wake_.notify_one();
	}

	// Before the graphics context, which can take long to enter.
	tickAudio(airing, output);

	// Nothing on air draws the replay during its intro, and its first picture must be
	// ready when that ends, so making room for it is not left to render(). Any other tick
	// does without the graphics context.
	if (gpu_ && gpuSizeWaits) {
		uint32_t gpuWidth = 0;
		uint32_t gpuHeight = 0;
		obs_enter_graphics();
		{
			// The size is read in here because a render() on another thread may have
			// prepared a newer one while this waited to enter.
			const std::lock_guard lock(picturesMutex_);
			gpuSizeWaits_ = false;
			gpuWidth = gpuWidth_;
			gpuHeight = gpuHeight_;
		}
		prepareGpu(gpuWidth, gpuHeight);
		obs_leave_graphics();
	}
}

void ReplayPlayer::prepareGpu(uint32_t width, uint32_t height) noexcept
{
	// A picture of a size the GpuPictures is not prepared for could not be published.
	// Preparing it changes the generation, which brings that picture back; when it cannot
	// be prepared, the picture comes back in memory instead.
	if (!gpuRefused_ && width != 0 && (width != preparedWidth_ || height != preparedHeight_)) {
		preparedWidth_ = width;
		preparedHeight_ = height;
		if (!gpu_->prepare(width, height)) {
			gpuRefused_ = true;
			decodeInMemory();
		}
	}
	const uint64_t generation = gpu_->generation();
	if (generation != gpuGeneration_) {
		gpuGeneration_ = generation;
		republish();
	}
}

bool ReplayPlayer::render(PictureRenderer &renderer, uint32_t width, uint32_t height) noexcept
{
	bool took = false;
	uint32_t gpuWidth = 0;
	uint32_t gpuHeight = 0;
	{
		const std::lock_guard lock(picturesMutex_);
		if (fresh_) {
			std::swap(front_, ready_);
			fresh_ = false;
			took = true;
		}
		gpuSizeWaits_ = false;
		gpuWidth = gpuWidth_;
		gpuHeight = gpuHeight_;
	}
	// The clip the last tick took in, which a tick on another thread may change while
	// this render() draws. Taken after the copy, so that the copy is never of a later
	// clip, which would be dropped.
	uint64_t clip = 0;
	uint64_t oldest = 0;
	{
		const std::lock_guard lock(mutex_);
		clip = state_.clip;
		oldest = oldest_;
	}
	if (onScreen_ && onScreen_->clip < oldest) {
		onScreen_.reset();
	}
	if (gpu_) {
		prepareGpu(gpuWidth, gpuHeight);
	}

	// Whatever is on screen of a clip before is held until a picture of this one is taken,
	// so until a copy says there is one the GpuPictures is not asked to switch.
	const bool held = onScreen_ && onScreen_->clip != clip;
	const Copy &copy = copies_[front_];
	const bool ofClip = copy.clip == clip;
	if (took && ofClip && !copy.onGpu) {
		if (renderer.upload(copy.picture)) {
			onScreen_ = Shown{clip,
					  copy.frame,
					  copy.picture.width,
					  copy.picture.height,
					  false,
					  gpuRefused_ ? gpu_->refusal() : copy.fallback};
		} else {
			onScreen_.reset();
		}
	} else if (gpu_ && ofClip && copy.onGpu) {
		// The picture published last may be newer than the copy that said one was, even of
		// a later clip. When it cannot be taken yet the one on screen may be of a clip
		// before, which goes unless it is held. One of this clip stays, also at the size
		// the GpuPictures had room for before.
		const std::optional<GpuPictures::Tag> tag = gpu_->latch();
		if (tag && tag->clip >= clip) {
			onScreen_ = Shown{tag->clip, tag->frame, tag->width, tag->height, true};
		} else if (!held) {
			onScreen_.reset();
		}
	}
	const bool drawn = onScreen_ && drawFitted(*onScreen_, renderer, width, height);

	const std::lock_guard lock(mutex_);
	if (drawn) {
		state_.width = onScreen_->width;
		state_.height = onScreen_->height;
		state_.fallback = onScreen_->fallback;
	}
	if (drawn && onScreen_->clip == state_.clip) {
		state_.drawn = onScreen_->frame;
	} else {
		state_.drawn.reset();
	}
	return drawn;
}

bool ReplayPlayer::drawFitted(const Shown &shown, PictureRenderer &renderer, uint32_t width, uint32_t height) noexcept
{
	uint32_t fitWidth = width;
	uint32_t fitHeight = height;
	const uint64_t pictureWidth = shown.width;
	const uint64_t pictureHeight = shown.height;
	const uint64_t across = width * pictureHeight;
	const uint64_t down = height * pictureWidth;
	// To the nearest pixel, so that 1920 by 1080 fills 853 by 480.
	if (across > down) {
		fitWidth = static_cast<uint32_t>((down + pictureHeight / 2) / pictureHeight);
	} else if (across < down) {
		fitHeight = static_cast<uint32_t>((across + pictureWidth / 2) / pictureWidth);
	}
	const uint32_t left = (width - fitWidth) / 2;
	const uint32_t top = (height - fitHeight) / 2;
	gs_matrix_push();
	gs_matrix_translate3f(static_cast<float>(left), static_cast<float>(top), 0.0f);
	const bool drawn = shown.onGpu ? gpu_->draw(renderer, fitWidth, fitHeight) : renderer.draw(fitWidth, fitHeight);
	gs_matrix_pop();
	return drawn;
}

void ReplayPlayer::tickAudio(const Airing &airing, const AudioOutput *output) noexcept
{
	AudioTimeline *timeline = output && output->sink && timeline_ ? &*timeline_ : nullptr;
	AudioTick tick;
	if (output) {
		tick.videoTime = output->videoTime;
		tick.interval = output->interval;
	}
	tick.withAudio = airing.withAudio && timeline && !playhead_.empty();
	tick.slowMotion = airing.slowMotion;
	tick.shown = clip_;
	tick.clipStart = playhead_.firstTime();
	tick.clipEnd = playhead_.lastTime();
	tick.position = playhead_.position();
	tick.rate = playhead_.rate();
	tick.playing = playhead_.playing();
	tick.scrubbing = playhead_.scrubbing();

	bool ready = false;
	bool silent = !mayHaveAudio_;
	bool due = false;
	{
		// Also when nothing plays, since it tells the filler where the playhead is.
		AudioWindow::Reading reading(window_, tick);
		if (tick.withAudio) {
			if (heardClip_ == clip_) {
				reading.setGain(airing.gain);
			} else {
				reading.startGain(airing.gain);
			}
		}
		tick.pcm = reading.pcm();
		if (timeline) {
			timeline->tick(tick, *output->sink);
		}
		ready = tick.pcm != nullptr;
		due = AudioFiller::hasWork(tick, reading.covered(), AudioFillerConfig{}.ahead);
	}
	heardClip_ = tick.withAudio ? clip_ : 0;

	{
		const std::lock_guard lock(mutex_);
		audioWasOn_ = airing.withAudio;
		if (timeline) {
			audioEnd_ = timeline->end();
		}
		silent = silent || silentClip_ == clip_;
		due = due && !silent;
		audioDue_ = due;
	}
	if (due) {
		wake_.notify_one();
	}
	// A slow disk can make a clip without audio seem to miss it until it has been searched.
	watchMissingAudio(due, ready || silent);
}

void ReplayPlayer::watchMissingAudio(bool due, bool nothingMissing) noexcept
{
	if (nothingMissing) {
		missingAudioClip_ = 0;
	}
	// It is due while paused too, to be ready for play.
	if (nothingMissing || !due || !playhead_.playing()) {
		missingSince_.reset();
		return;
	}
	const Nanoseconds now = clock_();
	if (!missingSince_) {
		missingSince_ = now;
	}
	if (now - *missingSince_ >= kMissingAudioTime) {
		missingAudioClip_ = clip_;
	}
}

bool ReplayPlayer::decodeNext() noexcept
{
	Request request;
	if (!takeRequest(request, false)) {
		return false;
	}
	serve(request);
	return true;
}

void ReplayPlayer::serve(Request &request) noexcept
{
	if (request.forPictures) {
		decode(request);
	}
	if (!request.forAudio) {
		return;
	}
	{
		// A read can take long, and stop() may have come while the picture was decoded.
		const std::lock_guard lock(mutex_);
		if (stopping_) {
			return;
		}
	}
	fillAudio();
}

bool ReplayPlayer::takeRequest(Request &request, bool wait) noexcept
{
	std::unique_lock lock(mutex_);
	const auto picturesAsked = [this] {
		return requests_ != handled_ || (retryAt_ && clock_() >= *retryAt_);
	};
	const auto audioAsked = [this] {
		return audioDue_ || moreAudio_;
	};
	while (wait && !stopping_ && !picturesAsked() && !audioAsked()) {
		if (retryAt_) {
			wake_.wait_for(lock, saturatingSub(*retryAt_, clock_()));
		} else {
			wake_.wait(lock);
		}
	}
	if (stopping_) {
		return false;
	}
	request.forPictures = picturesAsked();
	request.forAudio = audioAsked();
	audioDue_ = false;
	if (!request.forPictures) {
		return request.forAudio;
	}
	// Whatever happens to it, a request is handled once, so that one that fails is not
	// tried again on every pass, but only at the time decode() sets for it, if any.
	handled_ = requests_;
	request.republish = std::exchange(republish_, false);
	request.inMemory = inMemory_;
	request.cacheMiB = loadedCacheMiB_;
	request.withAudio = airing_.withAudio;
	request.newClip = std::exchange(gopsPending_, false);
	if (request.newClip) {
		request.clip = loads_;
		request.gops = std::move(pendingGops_);
	}
	request.wanted = wanted_;
	return true;
}

void ReplayPlayer::decode(Request &request) noexcept
{
	retryAt_.reset();
	if (request.republish) {
		decoded_.reset();
		handedOff_.reset();
	}
	bool loading = request.newClip;
	try {
		bool opening = loading;
		if (request.inMemory && decoder_ && decoderOnGpu_) {
			// The decoder made in its place picks the clip up at the frame the playhead
			// is on.
			planner_.reset();
			decoder_.reset();
			decoded_.reset();
			handedOff_.reset();
			opening = true;
			blog(LOG_WARNING,
			     "[tapeloop] A replay player cannot show pictures decoded on the GPU, so it decodes "
			     "them in memory from now on. Replays work, but this costs CPU time: it is not the "
			     "optimal path");
		}
		if (loading) {
			decodingClip_ = request.clip;
			decoded_.reset();
			handedOff_.reset();
			filler_.reset();
			audioGops_.reset();
			fillerRetryAt_.reset();
			saidUnheard_ = false;
			if (!request.withAudio) {
				window_.prepare({}, Nanoseconds{0});
			}
			gops_ = std::move(request.gops);
		}
		if (opening && !planner_ && gops_) {
			if (!decoder_ && decoders_) {
				decoderOnGpu_ = gpu_ && !request.inMemory;
				decoder_ = decoders_(decoderOnGpu_);
			}
			if (decoder_) {
				DecodePlannerConfig config;
				config.clock = clock_;
				planner_ = std::make_unique<DecodePlanner>(*decoder_, config);
			}
		}
		if (opening && planner_) {
			// A decoder asked for the GPU may answer in memory, which only its pictures
			// tell. Until the first one the frames fit in either, since lowering the cap
			// later would give none back at once.
			size_t bytes = decodedCacheBytes(request.cacheMiB, FrameMemory::System, memory_.sizes);
			if (decoderOnGpu_) {
				bytes = std::min(bytes,
						 decodedCacheBytes(request.cacheMiB, memory_.onGpu, memory_.sizes));
			}
			setCacheBytes(bytes);
			planner_->load(
				gops_ ? std::make_unique<SharedGops>(gops_, damagedReads_, unavailableReads_, clock_)
				      : nullptr);
		}
		loading = false;

		if (!planner_ || !request.wanted || request.wanted->clip != decodingClip_) {
			return;
		}
		const Wanted wanted = *request.wanted;
		if (decoded_ && decoded_->frame == wanted.frame && decoded_->direction == wanted.direction) {
			return;
		}
		decoded_ = wanted;
		const DecodeResult result = planner_->frameAt(wanted.time);
		// A frame that cannot be decoded leaves the one before on screen.
		if (result.status == DecodeStatus::Ok && !(handedOff_ && handedOff_->frame == wanted.frame)) {
			if (const std::optional<decode::Picture> picture = decoder_->picture(result.frame)) {
				framesIn_ = picture->texture ? memory_.onGpu : FrameMemory::System;
				setCacheBytes(decodedCacheBytes(request.cacheMiB, framesIn_, memory_.sizes));
				if (handOff(*picture, wanted)) {
					handedOff_ = wanted;
				}
			}
		}
		if (result.status == DecodeStatus::OutOfMemory) {
			askAgainSoon();
			return;
		}
		if (result.retryAt) {
			decoded_.reset();
			retryAt_ = result.retryAt;
		}
		planner_->prefetch(wanted.direction);
	} catch (...) {
		// Out of memory. A planner that failed to take the new clip may still hold the
		// one before, whose frames must not show for it, and so may gops_.
		if (loading) {
			planner_.reset();
			gops_.reset();
		} else if (planner_) {
			askAgainSoon();
		}
	}
}

void ReplayPlayer::fillAudio() noexcept
{
	moreAudio_ = false;
	// Only written here. A tick may have asked again before that.
	if (!gops_ || silentClip_ == decodingClip_) {
		return;
	}
	if (!filler_) {
		const Nanoseconds before = clock_();
		if (fillerRetryAt_ && before < *fillerRetryAt_) {
			return;
		}
		try {
			if (!audioDecoder_ && audioDecoders_) {
				audioDecoder_ = audioDecoders_();
			}
			if (audioDecoder_) {
				audioGops_ =
					std::make_unique<SharedGops>(gops_, damagedReads_, unavailableReads_, clock_);
				AudioFillerConfig config;
				config.clock = clock_;
				filler_.emplace(window_, *audioGops_, *audioDecoder_, decodingClip_, config);
			}
		} catch (const std::bad_alloc &) {
			// Paced and said as the filler does it when its own memory runs out.
			const Nanoseconds after = clock_();
			const Nanoseconds pause =
				std::clamp(4 * (after - before), kGopRetryInterval, kMaxGopRetryInterval);
			fillerRetryAt_ = saturatingAdd(after, pause);
			sayUnheard({.problem = AudioFill::Problem::OutOfMemory, .reason = "out of memory"});
			return;
			// NOLINTNEXTLINE(bugprone-empty-catch): it is said below.
		} catch (...) {
		}
	}
	AudioFill fill{.again = AudioFill::Again::Never};
	if (filler_) {
		fill = filler_->work();
		sayUnheard(fill);
	} else {
		unplayableAudioClip_ = decodingClip_;
		blog(LOG_WARNING,
		     "[tapeloop] A replay plays without its audio, because no decoder could be made for it");
	}
	// What has to wait is asked for again by the ticks, for as long as they miss it.
	moreAudio_ = fill.again == AudioFill::Again::Now;
	if (fill.again == AudioFill::Again::Never) {
		const std::lock_guard lock(mutex_);
		silentClip_ = decodingClip_;
	}
}

void ReplayPlayer::sayUnheard(const AudioFill &fill) noexcept
{
	switch (fill.problem) {
	case AudioFill::Problem::None:
		break;
	case AudioFill::Problem::Unavailable:
	case AudioFill::Problem::OutOfMemory:
		// The files of a replay that was just marked are on their way.
		sayPaced(unavailableAudio_, clock_(), LOG_INFO,
			 "Part of the audio of a replay cannot be read, so it does not play until it can", fill.reason);
		break;
	case AudioFill::Problem::Damaged:
	case AudioFill::Problem::Unsupported:
		unplayableAudioClip_ = decodingClip_;
		if (!std::exchange(saidUnheard_, true)) {
			blog(LOG_WARNING, "[tapeloop] Part of the audio of a replay does not play: %s", fill.reason);
		}
		break;
	}
}

void ReplayPlayer::askAgainSoon() noexcept
{
	decoded_.reset();
	retryAt_ = saturatingAdd(clock_(), kGopRetryInterval);
}

void ReplayPlayer::setCacheBytes(size_t bytes) noexcept
{
	planner_->setMaxBytes(bytes);
	cacheBytes_ = bytes;
}

bool ReplayPlayer::handOff(const decode::Picture &picture, const Wanted &wanted)
{
	if (picture.width == 0 || picture.height == 0) {
		return false;
	}
	if (picture.texture) {
		return handOffGpu(picture, wanted);
	}
	if (decoderOnGpu_ && !saidNotOnGpu_) {
		saidNotOnGpu_ = true;
		if (neverOnGpu_ == DecodeFallback::None) {
			blog(LOG_WARNING,
			     "[tapeloop] The graphics card did not decode a replay, so the CPU does. Replays work, "
			     "but this costs CPU time: it is not the optimal path");
		} else {
			blog(LOG_WARNING,
			     "[tapeloop] This graphics card or OBS's renderer cannot share pictures with the "
			     "decoder, so the CPU decodes replays. Replays work, but this costs CPU time: it is not "
			     "the optimal path");
		}
	}
	const bool nv12 = picture.layout == decode::PixelLayout::Nv12;
	const uint32_t chromaWidth = (picture.width + 1) / 2;
	const uint32_t chromaHeight = (picture.height + 1) / 2;
	const std::array<uint32_t, 3> rowBytes{picture.width, nv12 ? chromaWidth * 2 : chromaWidth,
					       nv12 ? 0 : chromaWidth};
	const std::array<uint32_t, 3> rows{picture.height, chromaHeight, nv12 ? 0 : chromaHeight};
	size_t total = 0;
	for (size_t plane = 0; plane < 3; ++plane) {
		total += size_t{rowBytes[plane]} * rows[plane];
	}

	// Only render() reads the others, so this one is written without the lock, and it
	// grows only when a picture is larger than any before.
	Copy &copy = copies_[back_];
	copy.bytes.resize(total);
	copy.picture = picture;
	const std::span<uint8_t> bytes(copy.bytes);
	size_t at = 0;
	for (size_t plane = 0; plane < 3; ++plane) {
		if (rows[plane] == 0) {
			copy.picture.planes[plane] = nullptr;
			copy.picture.strides[plane] = 0;
			continue;
		}
		const std::span<uint8_t> to = bytes.subspan(at, size_t{rowBytes[plane]} * rows[plane]);
		const std::span<const uint8_t> from(picture.planes[plane],
						    size_t{rows[plane] - 1} * picture.strides[plane] + rowBytes[plane]);
		for (uint32_t row = 0; row < rows[plane]; ++row) {
			std::memcpy(to.subspan(size_t{row} * rowBytes[plane]).data(),
				    from.subspan(size_t{row} * picture.strides[plane]).data(), rowBytes[plane]);
		}
		copy.picture.planes[plane] = to.data();
		copy.picture.strides[plane] = rowBytes[plane];
		at += to.size();
	}
	copy.clip = wanted.clip;
	copy.frame = wanted.frame;
	copy.onGpu = false;
	copy.fallback = neverOnGpu_;
	if (decoderOnGpu_ && neverOnGpu_ == DecodeFallback::None) {
		copy.fallback = DecodeFallback::NotDecodedOnGpu;
	}

	const std::lock_guard lock(picturesMutex_);
	std::swap(back_, ready_);
	fresh_ = true;
	return true;
}

bool ReplayPlayer::handOffGpu(const decode::Picture &picture, const Wanted &wanted) noexcept
{
	if (!gpu_) {
		return false;
	}
	{
		const std::lock_guard lock(picturesMutex_);
		if (picture.width != gpuWidth_ || picture.height != gpuHeight_) {
			gpuSizeWaits_ = true;
		}
		gpuWidth_ = picture.width;
		gpuHeight_ = picture.height;
	}
	if (!gpu_->publish(picture, {wanted.clip, wanted.frame, picture.width, picture.height})) {
		return false;
	}
	Copy &copy = copies_[back_];
	copy.clip = wanted.clip;
	copy.frame = wanted.frame;
	copy.onGpu = true;

	const std::lock_guard lock(picturesMutex_);
	std::swap(back_, ready_);
	fresh_ = true;
	return true;
}

void ReplayPlayer::republish() noexcept
{
	{
		const std::lock_guard lock(mutex_);
		republish_ = true;
		++requests_;
	}
	wake_.notify_one();
}

void ReplayPlayer::decodeInMemory() noexcept
{
	{
		const std::lock_guard lock(mutex_);
		inMemory_ = true;
		++requests_;
	}
	wake_.notify_one();
}

void ReplayPlayer::decodeLoop() noexcept
{
	while (true) {
		Request request;
		if (!takeRequest(request, true)) {
			break;
		}
		serve(request);
	}
	// The decoders close on the thread that opened them.
	filler_.reset();
	audioGops_.reset();
	audioDecoder_.reset();
	planner_.reset();
	decoder_.reset();
	gops_.reset();
}

PlayerState ReplayPlayer::state() const noexcept
{
	const std::lock_guard lock(mutex_);
	return state_;
}

int32_t ReplayPlayer::rateAhead() const noexcept
{
	const std::lock_guard lock(mutex_);
	return ahead_.rate();
}

} // namespace tapeloop::obs
