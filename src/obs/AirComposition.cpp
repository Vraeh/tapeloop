// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "obs/AirComposition.hpp"

#include "core/FileIo.hpp"

#include <obs.hpp>
#include <util/base.h>
#include <util/platform.h>

#include <algorithm>
#include <chrono>
#include <memory>
#include <new>
#include <utility>

namespace tapeloop::obs {
namespace {

constexpr const char *kFadeId = "fade_transition";
// What a video gets to start playing before it counts as unreadable, how long past its
// length it may run, and how long past its length the way back may run, should their
// signals never come.
constexpr uint64_t kStartWait = 5'000'000'000;
constexpr uint64_t kEndSlack = 2'000'000'000;
constexpr uint64_t kStopSlack = 30'000'000'000;
// How often a video that started without telling its length is asked again, and for how long
// the time of one with no picture stands still once it ended.
constexpr uint64_t kProbeEvery = 250'000'000;
// How many ticks apart an outro to be stopped is asked whether its file is open.
constexpr uint64_t kStopTicks = 8;
// How long going on air waits for a transition just made to read its settings and for
// a video of its own to open.
constexpr uint64_t kSettleWait = 300'000'000;
// How much earlier than its length a play ends when its file stopped being readable.
constexpr uint64_t kCutShort = 500'000'000;
// How long going on air waits for OBS to say again that it cannot open an intro. It does
// within a few milliseconds, unless the disk is slow.
constexpr uint64_t kRetryWait = 100'000'000;

uint32_t durationOf(const AirTransition &transition)
{
	return static_cast<uint32_t>(std::clamp(transition.duration, kMinAirTransition, kMaxAirTransition).count());
}

uint64_t nanoseconds(int64_t milliseconds)
{
	return static_cast<uint64_t>(milliseconds) * 1'000'000;
}

bool registered(const char *id)
{
	return obs_source_get_display_name(id) != nullptr;
}

// The parts fill the canvas whatever their size, keeping their shape.
void fit(obs_source_t *transition)
{
	obs_video_info video = {};
	if (!obs_get_video_info(&video)) {
		return;
	}
	obs_transition_set_size(transition, video.base_width, video.base_height);
	obs_transition_set_scale_type(transition, OBS_TRANSITION_SCALE_ASPECT);
	obs_transition_set_alignment(transition, OBS_ALIGN_CENTER);
}

obs_source_t *sourceOf(calldata_t *call)
{
	return static_cast<obs_source_t *>(calldata_ptr(call, "source"));
}

void noteUnopened(obs_source_t *, obs_source_t *child, void *param) noexcept
{
	if ((obs_source_get_output_flags(child) & OBS_SOURCE_CONTROLLABLE_MEDIA) != 0 &&
	    obs_source_media_get_duration(child) <= 0) {
		*static_cast<bool *>(param) = true;
	}
}

// Whether OBS's media source gave out a picture since it last started: it has no size until
// then, and made not to clear at its end, it keeps it. Its time tells less, as sound alone
// moves that on too.
bool showedPicture(obs_source_t *video)
{
	return obs_source_get_width(video) > 0;
}

// Asked once OBS's media source opened its file, as it reads what that thread fills in.
bool soundAlone(obs_source_t *video)
{
	calldata_t data = {};
	long long frames = 0;
	const bool none = proc_handler_call(obs_source_get_proc_handler(video), "get_nb_frames", &data) &&
			  calldata_get_int(&data, "num_frames", &frames) && frames == 0;
	calldata_free(&data);
	return none;
}

// For a video that is stopped, before it starts again. Its sound is stamped from the last
// stop, and libobs takes it for the rest of what played before. It would be late by all the
// time since, and libobs makes room for that by delaying all of OBS's sound for good. Turning
// this on is the one call that makes it match the clocks again; on its own it changes nothing
// here.
void matchClocks(obs_source_t *video)
{
	obs_source_set_async_decoupled(video, true);
	obs_source_set_async_decoupled(video, false);
}

} // namespace

AirComposition::AirComposition(obs_source_t *replay, ReplayStore &store, AirListener &listener,
			       std::chrono::milliseconds outroWait)
	: replay_(obs_source_get_ref(replay)),
	  store_(store),
	  listener_(listener),
	  outroWait_(outroWait)
{
	signal_handler_connect(obs_get_signal_handler(), "channel_change", handleChannelChange, this);
	obs_add_main_rendered_callback(handleRendered, this);
	obs_add_tick_callback(handleTick, this);
	obs_add_main_render_callback(handleRender, this);
}

AirComposition::~AirComposition()
{
	destroy();
}

std::vector<std::string> AirComposition::transitionNames() const
{
	if (!catalog_) {
		return {};
	}
	return catalog_->names();
}

void AirComposition::setSettings(const AirSettings &settings)
{
	settings_ = settings;
	applyMedia(true);
	applyTransitions();
}

void AirComposition::prepare()
{
	applyMedia(true);
	const bool introAgain = makeAgain(intro_);
	const uint64_t introBy = os_gettime_ns() + kRetryWait;
	makeAgain(outro_);
	for (const Media *media : {&intro_, &outro_}) {
		if (media->made.present() && !media->source) {
			blog(LOG_WARNING, "[tapeloop] %s %s, so the replay goes on air without %s",
			     media->made.path.c_str(),
			     media->missing ? "is missing or cannot be opened" : "is still being looked for",
			     media->name);
		}
	}
	applyTransitions();
	awaitTransitions();
	if (introAgain) {
		awaitIntro(introBy);
	}
}

bool AirComposition::channelFree() const
{
	obs_source_t *current = obs_get_output_source(kAirChannel);
	const bool free = !current || current == onChannel_;
	obs_source_release(current);
	return free;
}

bool AirComposition::show(AirPhase part)
{
	if (onChannel_ && !leaving_ && part == (outroPending_ ? AirPhase::Outro : shown_)) {
		return true;
	}
	if (channelLost()) {
		listener_.wentOffAir();
		return true;
	}
	if (part != AirPhase::Source) {
		Media &broken = part == AirPhase::Intro ? intro_ : outro_;
		if (broken.gaveUp) {
			noteUnplayable(broken);
			return false;
		}
	}
	endHold();

	obs_source_t *target = partSource(part);
	// Watched before it goes on air, as a video says it started from the next tick on.
	const uint64_t now = os_gettime_ns();
	const AirMedia &media = part == AirPhase::Intro ? intro_.made : outro_.made;
	const bool video = part != AirPhase::Source && media.kind == AirMediaKind::Video;
	const bool videoOutro = video && part == AirPhase::Outro;
	giveUpAt_ = now + kStartWait;
	const bool outroOpened = videoOutro && !stopOwed_;
	if (videoOutro && onChannel_ && !leaving_ && !(outroOpened && soundAlone(target)) && holdOutro()) {
		return true;
	}
	if (part == AirPhase::Source) {
		watch(nullptr, nullptr, 0);
	} else if (video) {
		watch(target, nullptr, giveUpAt_);
	} else {
		watch(nullptr, nullptr, now + nanoseconds(media.imageTime.count()));
	}

	// One still playing goes on by the clock it has, and matched again, its sound can come late.
	if (video && !videoOutro && intro_.wentOff.exchange(false)) {
		matchClocks(target);
	}

	if (!onChannel_ || leaving_) {
		if (video && !videoOutro && (leaving_ || ticks_ < goneSeenAtTick_)) {
			// Held by the way back, or let go before a source pass could see it, it never
			// goes inactive as libobs sees it, so going on air would not start it over.
			// Should it have gone inactive, it starts a tick apart, of which the watch sees
			// the first.
			obs_source_media_restart(target);
		}
		if (in_) {
			fit(in_);
			if (!obs_transition_start(in_, OBS_TRANSITION_MODE_AUTO, durationOf(settings_.into), target)) {
				obs_transition_set(in_, target);
			}
			takeChannel(in_);
		} else {
			takeChannel(target);
		}
		if (out_) {
			endTransition(out_, nullptr);
		}
		leaving_ = false;
	} else {
		cutTo(target);
	}
	shown_ = part;
	if (videoOutro) {
		// Last, as only a video that is showing starts.
		startOutro();
	} else {
		stopOutro();
	}
	return true;
}

void AirComposition::cutTo(obs_source_t *target)
{
	if (onChannel_ == in_) {
		endTransition(in_, target);
	} else {
		takeChannel(target);
	}
}

bool AirComposition::holdOutro()
{
	std::shared_ptr<obs_source_t> held;
	try {
		held.reset(obs_source_get_ref(outro_.source), obs_source_release);
	} catch (const std::bad_alloc &) {
		return false;
	}
	outroPending_ = true;
	obs_source_inc_showing(outro_.source);
	watch(outro_.source, nullptr, os_gettime_ns() + nanoseconds(outroWait_.count()));
	{
		const std::lock_guard lock(mutex_);
		held_ = std::move(held);
		cutPending_ = true;
	}
	holding_.store(true, std::memory_order_relaxed);
	startOutro();
	return true;
}

void AirComposition::cutToOutro(bool late)
{
	if (channelLost()) {
		listener_.wentOffAir();
		return;
	}
	cutTo(outro_.source);
	shown_ = AirPhase::Outro;
	// Only now, so that every frame is drawn by one or the other.
	endHold();
	if (late && obs_source_get_width(outro_.source) == 0) {
		// Still no frame. What it has may be a sound without a picture, and nobody heard the
		// start of it.
		watch(outro_.source, nullptr, giveUpAt_);
		startOutro();
	} else {
		probeDuration();
	}
	listener_.outroShown();
}

void AirComposition::endHold()
{
	if (!outroPending_) {
		return;
	}
	outroPending_ = false;
	holding_.store(false, std::memory_order_relaxed);
	std::shared_ptr<obs_source_t> held;
	{
		const std::lock_guard lock(mutex_);
		held_.swap(held);
		cutPending_ = false;
	}
	obs_source_dec_showing(outro_.source);
}

void AirComposition::startOutro()
{
	outroStarted_ = true;
	stopOwed_ = false;
	// It played off air as it was made, at the least.
	matchClocks(outro_.source);
	obs_source_media_restart(outro_.source);
}

void AirComposition::stopOutro()
{
	if (!outroStarted_) {
		return;
	}
	// Stopped while it opens its file, OBS's media source would not say if it cannot, and one
	// that cannot be played would never be made again. It is past time zero once it opened.
	stopOwed_ = !outro_.ended && obs_source_media_get_time(outro_.source) <= 0;
	if (!stopOwed_) {
		outroStarted_ = false;
		obs_source_media_stop(outro_.source);
	}
}

bool AirComposition::leave()
{
	if (!onChannel_ || channelLost()) {
		return false;
	}
	endHold();
	if (shown_ != AirPhase::Outro) {
		stopOutro();
	}
	// Nothing is shown during a way back. A replay put on air in one comes here only if it
	// ran out of memory before it played, and the rest of the way back is cut.
	obs_source_t *from = partSource(shown_);
	if (!from || !out_) {
		cut();
		return false;
	}
	const uint32_t duration = durationOf(settings_.back);
	watch(nullptr, out_, os_gettime_ns() + nanoseconds(duration) + kStopSlack);
	fit(out_);
	obs_transition_set(out_, from);
	if (!obs_transition_start(out_, OBS_TRANSITION_MODE_AUTO, duration, nullptr)) {
		cut();
		return false;
	}
	// The part on air goes on through the way back: the way back holds it before the
	// transition that showed it lets go, so it never stops in between.
	takeChannel(out_);
	if (in_) {
		endTransition(in_, nullptr);
	}
	shown_ = AirPhase::Live;
	leaving_ = true;
	return true;
}

void AirComposition::cut(bool closing)
{
	offAir(true, closing);
}

void AirComposition::destroy()
{
	if (destroyed_) {
		return;
	}
	destroyed_ = true;
	offAir(true);
	// Each waits for a tick or a pass running now, after which nothing is handed to the UI
	// thread and the outro is not drawn off air. The signals wait in the same way for a
	// handler running now.
	obs_remove_tick_callback(handleTick, this);
	obs_remove_main_render_callback(handleRender, this);
	obs_remove_main_rendered_callback(handleRendered, this);
	signal_handler_disconnect(obs_get_signal_handler(), "channel_change", handleChannelChange, this);
	releaseTransition(in_);
	releaseTransition(out_);
	releaseMedia(intro_);
	releaseMedia(outro_);
	intro_.look.reset();
	outro_.look.reset();
	if (offAirTarget_) {
		obs_enter_graphics();
		gs_texrender_destroy(offAirTarget_);
		obs_leave_graphics();
		offAirTarget_ = nullptr;
	}
	obs_source_release(replay_);
	replay_ = nullptr;
	alive_.reset();
}

obs_source_t *AirComposition::partSource(AirPhase part) const noexcept
{
	switch (part) {
	case AirPhase::Intro:
		return intro_.source;
	case AirPhase::Source:
		return replay_;
	case AirPhase::Outro:
		return outro_.source;
	case AirPhase::Live:
		break;
	}
	return nullptr;
}

TransitionTemplate AirComposition::pick(const std::string &name) const
{
	if (name.empty()) {
		return {kFadeId, {}};
	}
	std::optional<TransitionTemplate> found = catalog_ ? catalog_->find(name) : std::nullopt;
	if (found && registered(found->id.c_str())) {
		return std::move(*found);
	}
	blog(LOG_WARNING, "[tapeloop] OBS has no transition named %s, so the replay fades", name.c_str());
	return {kFadeId, {}};
}

void AirComposition::makeTransition(obs_source_t *&transition, TransitionTemplate &made, const AirTransition &wanted,
				    const char *name)
{
	TransitionTemplate picked = pick(wanted.name);
	if (transition && picked == made) {
		return;
	}
	releaseTransition(transition);
	made = std::move(picked);
	if (!registered(made.id.c_str())) {
		blog(LOG_WARNING, "[tapeloop] OBS has no %s, so the replay cuts", made.id.c_str());
		return;
	}
	OBSDataAutoRelease settings = made.settingsJson.empty() ? nullptr
								: obs_data_create_from_json(made.settingsJson.c_str());
	transition = obs_source_create_private(made.id.c_str(), name, settings);
	if (transition && obs_source_get_type(transition) != OBS_SOURCE_TYPE_TRANSITION) {
		obs_source_release(transition);
		transition = nullptr;
	}
	if (transition) {
		signal_handler_connect(obs_source_get_signal_handler(transition), "transition_stop",
				       handleTransitionStop, this);
		settling_ = true;
		madeAtTick_ = ticks_;
	}
}

void AirComposition::releaseTransition(obs_source_t *&transition)
{
	if (!transition) {
		return;
	}
	signal_handler_disconnect(obs_source_get_signal_handler(transition), "transition_stop", handleTransitionStop,
				  this);
	obs_transition_clear(transition);
	obs_source_release(transition);
	transition = nullptr;
}

void AirComposition::applyTransitions()
{
	if (destroyed_ || onChannel_) {
		return;
	}
	makeTransition(in_, inMade_, settings_.into, "Tapeloop in");
	makeTransition(out_, outMade_, settings_.back, "Tapeloop out");
}

bool AirComposition::transitionReady(obs_source_t *transition) const
{
	if (!transition) {
		return true;
	}
	// A tick reaches this callback before the sources, so one source pass has run only
	// after the second.
	if (ticks_ < madeAtTick_ + 2) {
		return false;
	}
	if (!obs_transition_fixed(transition)) {
		return true;
	}
	bool unopened = false;
	obs_source_enum_full_tree(transition, noteUnopened, &unopened);
	return !unopened;
}

void AirComposition::awaitTransitions()
{
	if (!settling_) {
		return;
	}
	settling_ = false;
	const uint64_t giveUp = os_gettime_ns() + kSettleWait;
	while (!transitionReady(in_) || !transitionReady(out_)) {
		if (os_gettime_ns() >= giveUp) {
			blog(LOG_WARNING, "[tapeloop] A transition is not ready yet, so it may run short this once");
			return;
		}
		os_sleep_ms(1);
	}
}

void AirComposition::awaitIntro(uint64_t giveUp) const
{
	while (intro_.source && !intro_.gaveUp && obs_source_media_get_time(intro_.source) <= 0 &&
	       os_gettime_ns() < giveUp) {
		os_sleep_ms(1);
	}
}

std::string AirComposition::missingIntro() const
{
	return !destroyed_ && intro_.missing ? intro_.made.path : std::string();
}

std::string AirComposition::missingOutro() const
{
	return !destroyed_ && outro_.missing ? outro_.made.path : std::string();
}

std::string AirComposition::unplayableIntro() const
{
	return !destroyed_ && intro_.unplayable ? intro_.made.path : std::string();
}

std::string AirComposition::unplayableOutro() const
{
	return !destroyed_ && outro_.unplayable ? outro_.made.path : std::string();
}

bool AirComposition::showedNothing(const Media &media)
{
	return media.unplayable || media.gaveUp;
}

void AirComposition::updateMedia(Media &media, const AirMedia &wanted, bool again)
{
	if (media.made != wanted) {
		releaseMedia(media);
		media.look.reset();
		media.missing = false;
		media.unplayable = false;
		media.made = wanted;
		again = true;
	}
	if (!wanted.present() || (media.source && !showedNothing(media))) {
		return;
	}
	if (media.look && media.look->done()) {
		const bool found = media.look->found();
		media.look.reset();
		if (!found) {
			if (!media.missing) {
				blog(LOG_WARNING, "[tapeloop] %s is not there, so there is no %s", wanted.path.c_str(),
				     media.name);
			}
			releaseMedia(media);
			media.unplayable = false;
		} else if (!media.source) {
			makeMedia(media);
		}
		media.missing = !media.source;
	}
	if (again && !media.look && (!media.source || showedNothing(media))) {
		media.look = store_.lookFor(pathFromUtf8(wanted.path));
	}
}

void AirComposition::makeMedia(Media &media)
{
	const bool video = media.made.kind == AirMediaKind::Video;
	// The outro is started ahead of going on air instead, which must not start it over.
	const bool startsOnAir = &media != &outro_;
	const char *id = video ? "ffmpeg_source" : "image_source";
	if (!registered(id)) {
		blog(LOG_WARNING, "[tapeloop] OBS has no %s, so there is no %s", id, media.name);
		return;
	}
	OBSDataAutoRelease settings = obs_data_create();
	if (video) {
		obs_data_set_bool(settings, "is_local_file", true);
		obs_data_set_string(settings, "local_file", media.made.path.c_str());
		// Played once from the start each time it goes on air, holding its last frame
		// until the composition moves on, and kept open in between so that it starts at
		// once.
		obs_data_set_bool(settings, "looping", false);
		obs_data_set_bool(settings, "restart_on_activate", startsOnAir);
		obs_data_set_bool(settings, "clear_on_media_end", false);
		obs_data_set_bool(settings, "close_when_inactive", false);
	} else {
		obs_data_set_string(settings, "file", media.made.path.c_str());
	}
	media.openAgain = false;
	media.heard = false;
	media.gaveUp = false;
	media.ended = false;
	media.wentOff = false;
	media.source = obs_source_create_private(id, media.name, settings);
	if (media.source && video) {
		signal_handler_t *signals = obs_source_get_signal_handler(media.source);
		obs_source_add_audio_capture_callback(media.source, noteHeard, &media);
		signal_handler_connect(signals, "media_started", handleMediaStarted, this);
		// Called in this order, so whether OBS gave up on the file is known to the second.
		signal_handler_connect(signals, "media_ended", noteMediaEnded, &media);
		signal_handler_connect(signals, "media_ended", handleMediaEnded, this);
		signal_handler_connect(signals, "deactivate", noteWentOff, &media);
		// It opens its file on a thread of its own, and may have given up on it already.
		if (obs_source_media_get_state(media.source) == OBS_MEDIA_STATE_ENDED) {
			noteEnd(media, media.source);
		}
		if (!startsOnAir) {
			// Made without it, it plays at once, off air. Making it with it and turning it off
			// would not do: an update frees the options that the thread opening the file reads.
			outroStarted_ = true;
			stopOutro();
		}
	}
}

void AirComposition::releaseMedia(Media &media)
{
	if (!media.source) {
		return;
	}
	signal_handler_t *signals = obs_source_get_signal_handler(media.source);
	signal_handler_disconnect(signals, "media_started", handleMediaStarted, this);
	signal_handler_disconnect(signals, "media_ended", noteMediaEnded, &media);
	signal_handler_disconnect(signals, "media_ended", handleMediaEnded, this);
	signal_handler_disconnect(signals, "deactivate", noteWentOff, &media);
	obs_source_remove_audio_capture_callback(media.source, noteHeard, &media);
	obs_source_release(media.source);
	media.source = nullptr;
	media.gaveUp = false;
	if (&media == &outro_) {
		outroStarted_ = false;
		stopOwed_ = false;
	}
}

void AirComposition::applyMedia(bool again)
{
	// What is on air stays as it is until it goes off.
	if (destroyed_ || onChannel_) {
		return;
	}
	updateMedia(intro_, settings_.intro, again);
	updateMedia(outro_, settings_.outro, again);
}

bool AirComposition::makeAgain(Media &media)
{
	if (destroyed_ || onChannel_ || !media.source) {
		return false;
	}
	// One that did not open yet, or did only after its time on air, is kept: made again, it
	// would start over.
	if (!media.gaveUp && !media.openAgain) {
		return false;
	}
	releaseMedia(media);
	makeMedia(media);
	media.missing = !media.source;
	media.unplayable = media.unplayable && media.source != nullptr;
	return true;
}

AirComposition::Media *AirComposition::videoOnAir() noexcept
{
	if (shown_ != AirPhase::Intro && shown_ != AirPhase::Outro) {
		return nullptr;
	}
	Media &media = shown_ == AirPhase::Intro ? intro_ : outro_;
	return media.source && media.made.kind == AirMediaKind::Video ? &media : nullptr;
}

void AirComposition::judgeVideo()
{
	Media *media = videoOnAir();
	if (!media) {
		return;
	}
	const bool pictured = showedPicture(media->source);
	const bool opened = media->heard || obs_source_media_get_time(media->source) > 0;
	media->openAgain = opened && !(pictured && playedOut(media->source));
	if (media == &outro_ && opened && soundAlone(media->source)) {
		media->unplayable = false;
	} else if (!pictured) {
		noteUnplayable(*media);
	}
}

bool AirComposition::playedOut(obs_source_t *video)
{
	const int64_t length = obs_source_media_get_duration(video);
	const bool timed = obs_source_media_get_time(video) > 0;
	const std::lock_guard lock(mutex_);
	// A video of a single frame can be over before OBS says it started.
	const uint64_t played = endedAt_ > startedAt_ ? endedAt_ - startedAt_ : nanoseconds(length);
	return timed && endedAt_ != 0 && (length <= 0 || played + kCutShort >= nanoseconds(length));
}

void AirComposition::noteUnplayable(Media &media)
{
	media.unplayable = true;
	blog(LOG_WARNING, "[tapeloop] %s could not be played, so the %s showed nothing", media.made.path.c_str(),
	     media.name);
}

bool AirComposition::holdsChannel() const
{
	obs_source_t *current = obs_get_output_source(kAirChannel);
	const bool held = current && current == onChannel_;
	obs_source_release(current);
	return held;
}

bool AirComposition::channelLost()
{
	obs_source_t *current = obs_get_output_source(kAirChannel);
	const bool lost = current != onChannel_;
	obs_source_release(current);
	if (lost) {
		blog(LOG_INFO, "[tapeloop] Another source took the replay's channel, so the replay is off air");
		offAir(false);
	}
	return lost;
}

void AirComposition::takeChannel(obs_source_t *source)
{
	{
		const std::lock_guard lock(mutex_);
		expected_ = source;
		onAir_ = true;
	}
	armed_.store(true, std::memory_order_relaxed);
	onChannel_ = source;
	obs_set_output_source(kAirChannel, source);
}

void AirComposition::endTransition(obs_source_t *transition, obs_source_t *showing)
{
	// Until it stops, the way in holds the part as its second source and the way back,
	// which goes to nothing, as its first.
	obs_source_t *held = obs_transition_get_source(transition, transition == out_ ? OBS_TRANSITION_SOURCE_A
										      : OBS_TRANSITION_SOURCE_B);
	const bool running = held != nullptr;
	obs_source_release(held);
	// Setting it ends the run without telling the transition, so a stinger's video and
	// audio would go on under what comes next.
	obs_transition_set(transition, showing);
	if (running) {
		obs_transition_force_stop(transition);
	}
}

void AirComposition::watch(obs_source_t *media, obs_source_t *transition, uint64_t deadline)
{
	if (Media *leaving = videoOnAir(); leaving && showedPicture(leaving->source)) {
		leaving->unplayable = false;
	}
	const std::lock_guard lock(mutex_);
	++watch_;
	watchedMedia_ = media;
	outroWatched_ = media && media == outro_.source;
	started_ = false;
	startedAt_ = 0;
	endedAt_ = 0;
	probe_ = false;
	ended_ = false;
	blindEnd_ = false;
	stillSince_ = 0;
	watchedTransition_ = transition;
	stopped_ = false;
	deadline_ = deadline;
	reprobe_ = false;
	cutPending_ = false;
}

void AirComposition::offAir(bool emptyChannel, bool closing)
{
	const bool wasOnAir = onChannel_ != nullptr;
	watch(nullptr, nullptr, 0);
	{
		const std::lock_guard lock(mutex_);
		onAir_ = false;
		expected_ = nullptr;
		lost_ = false;
	}
	armed_.store(false, std::memory_order_relaxed);
	if (onChannel_ && emptyChannel && holdsChannel()) {
		obs_set_output_source(kAirChannel, nullptr);
	}
	onChannel_ = nullptr;
	if (in_) {
		endTransition(in_, nullptr);
	}
	if (out_) {
		endTransition(out_, nullptr);
	}
	endHold();
	stopOutro();
	if (wasOnAir) {
		// Read once the parts are let go. A tick reaches this callback before the sources,
		// so a source pass that saw them go has run only after the second.
		goneSeenAtTick_ = ticks_ + 2;
	}
	shown_ = AirPhase::Live;
	leaving_ = false;
	applyMedia(!closing);
}

void AirComposition::onTask(const Task &task)
{
	if (stopOwed_) {
		stopOutro();
	}
	// The channel's signal may come from anywhere, so it is checked against the channel.
	if (task.lost && onChannel_ && channelLost()) {
		listener_.wentOffAir();
		return;
	}
	if (task.watch != watch_) {
		return;
	}
	if (task.cut && outro_.gaveUp) {
		// What is on air stays there for the way back.
		endHold();
		noteUnplayable(outro_);
		listener_.partEnded();
		return;
	}
	if (task.cut) {
		cutToOutro(task.late);
		if (task.watch != watch_) {
			return;
		}
	}
	if (task.probe) {
		probeDuration();
	}
	if (!task.ended) {
		return;
	}
	if (leaving_) {
		offAir(true);
		listener_.wentOffAir();
	} else {
		judgeVideo();
		listener_.partEnded();
	}
}

void AirComposition::probeDuration()
{
	obs_source_t *media = partSource(shown_);
	const int64_t length = media ? obs_source_media_get_duration(media) : 0;
	const int64_t time = media ? obs_source_media_get_time(media) : 0;
	const bool framed = media && obs_source_get_width(media) != 0;
	const Media *video = videoOnAir();
	const bool gaveUp = video && video->gaveUp;
	const uint64_t now = os_gettime_ns();
	const std::lock_guard lock(mutex_);
	if (!started_) {
		return;
	}
	if (gaveUp) {
		// It may have before it was started, and then it says no more.
		deadline_ = now;
		reprobe_ = false;
		return;
	}
	if (blindEnd_ && (!framed || length <= 0)) {
		if (stillSince_ == 0 || time != time_) {
			time_ = time;
			stillSince_ = now;
		}
		// Its time moves with each frame, which may be a while apart.
		reprobe_ = now < stillSince_ + (framed ? kEndSlack : kProbeEvery);
		deadline_ = reprobe_ ? now + kProbeEvery : now;
		return;
	}
	if (length > 0) {
		// From now, as it has none until its file is open, however long that took.
		deadline_ = now + nanoseconds(length) + kEndSlack;
	} else if (time > 0) {
		if (stillSince_ == 0) {
			time_ = time;
			stillSince_ = now;
		}
		if (time == time_) {
			// A video of a single frame can be over before OBS says it started, and then no end is
			// still to come. While one plays, its time is when its next frame is due, or later.
			reprobe_ = now < stillSince_ + nanoseconds(time) + kEndSlack;
			deadline_ = reprobe_ ? now + kProbeEvery : now;
			return;
		}
		// It plays without a length to go by, so only its end ends it.
		deadline_ = 0;
	} else if (now < giveUpAt_) {
		deadline_ = now + kProbeEvery;
		reprobe_ = true;
		return;
	} else {
		// Nothing came of it in all this time.
		deadline_ = now;
	}
	reprobe_ = false;
}

uint64_t AirComposition::readyWatch()
{
	std::shared_ptr<obs_source_t> outro;
	uint64_t watch = 0;
	{
		const std::lock_guard lock(mutex_);
		// It lets go of the picture of the play before, and only then says it started.
		if (!cutPending_ || !started_) {
			return 0;
		}
		outro = held_;
		watch = watch_;
	}
	return obs_source_get_width(outro.get()) != 0 ? watch : 0;
}

void AirComposition::handleTick(void *data, float) noexcept
{
	auto &self = *static_cast<AirComposition *>(data);
	++self.ticks_;
	// Of the tick before, should libobs have drawn no pass since.
	self.handOver();
	const bool stop = self.stopOwed_.load(std::memory_order_relaxed) && self.ticks_ % kStopTicks == 0;
	if (!self.armed_.load(std::memory_order_relaxed) && !stop) {
		return;
	}
	// A frame there now is taken in by the ticks of this pass and drawn by handleRender(), so
	// it is what shows from this pass on, whenever the UI thread cuts.
	const uint64_t ready = self.holding_.load(std::memory_order_relaxed) ? self.readyWatch() : 0;
	const uint64_t now = os_gettime_ns();
	std::unique_ptr<Task> task;
	{
		const std::lock_guard lock(self.mutex_);
		const bool due = self.deadline_ != 0 && now >= self.deadline_;
		const bool framed = ready == self.watch_;
		const bool cut = self.cutPending_ && (framed || due || self.outro_.gaveUp);
		const bool probe = self.probe_ || (due && self.reprobe_);
		// An outro held back that ended already ends the part once it was cut to.
		const bool ended = !self.cutPending_ && (self.ended_ || self.stopped_ || (due && !self.reprobe_));
		if (!self.lost_ && !cut && !probe && !ended && !stop) {
			return;
		}
		// Should it fail, the next tick tries again.
		std::unique_ptr<Task> made(new (std::nothrow) Task);
		if (!made) {
			return;
		}
		made->alive = self.alive_;
		made->composition = &self;
		made->watch = self.watch_;
		made->lost = std::exchange(self.lost_, false);
		made->cut = cut;
		made->late = cut && !framed;
		made->probe = probe;
		made->ended = ended;
		task = std::move(made);
		self.probe_ = false;
		if (due || cut) {
			self.deadline_ = 0;
			self.reprobe_ = false;
		}
		if (cut) {
			self.cutPending_ = false;
		}
		if (ended) {
			self.watchedMedia_ = nullptr;
			self.watchedTransition_ = nullptr;
			self.ended_ = false;
			self.stopped_ = false;
		}
	}
	self.seen_ = std::move(task);
}

void AirComposition::handleRendered(void *data) noexcept
{
	static_cast<AirComposition *>(data)->handOver();
}

void AirComposition::handOver() noexcept
{
	if (seen_) {
		obs_queue_task(OBS_TASK_UI, runTask, seen_.release(), false);
	}
}

// Draws the outro held back where nobody sees it. libobs keeps a frame for the next draw
// only until the next tick, so without this a cut in a pass with no new frame would show the
// last picture drawn, of the play before.
void AirComposition::handleRender(void *data, uint32_t, uint32_t) noexcept
{
	auto &self = *static_cast<AirComposition *>(data);
	if (!self.holding_.load(std::memory_order_relaxed)) {
		return;
	}
	std::shared_ptr<obs_source_t> outro;
	{
		const std::lock_guard lock(self.mutex_);
		outro = self.held_;
	}
	if (!outro) {
		return;
	}
	if (!self.offAirTarget_) {
		self.offAirTarget_ = gs_texrender_create(GS_RGBA, GS_ZS_NONE);
	}
	gs_texrender_reset(self.offAirTarget_);
	if (gs_texrender_begin(self.offAirTarget_, 1, 1)) {
		gs_ortho(0.0f, 1.0f, 0.0f, 1.0f, -100.0f, 100.0f);
		obs_source_video_render(outro.get());
		gs_texrender_end(self.offAirTarget_);
	}
}

void AirComposition::runTask(void *param) noexcept
{
	const std::unique_ptr<Task> task(static_cast<Task *>(param));
	if (!task->alive.lock()) {
		return;
	}
	try {
		task->composition->onTask(*task);
	} catch (...) {
		blog(LOG_ERROR, "[tapeloop] Following the replay on air failed");
	}
}

void AirComposition::handleChannelChange(void *data, calldata_t *call) noexcept
{
	if (calldata_int(call, "channel") != kAirChannel) {
		return;
	}
	auto &self = *static_cast<AirComposition *>(data);
	obs_source_t *source = sourceOf(call);
	const std::lock_guard lock(self.mutex_);
	if (self.onAir_ && source != self.expected_) {
		self.lost_ = true;
	}
}

void AirComposition::handleMediaStarted(void *data, calldata_t *call) noexcept
{
	auto &self = *static_cast<AirComposition *>(data);
	obs_source_t *source = sourceOf(call);
	const std::lock_guard lock(self.mutex_);
	if (source != self.watchedMedia_ || self.started_) {
		return;
	}
	self.started_ = true;
	self.startedAt_ = os_gettime_ns();
	if (self.cutPending_) {
		// The cut asks for its length.
		return;
	}
	self.probe_ = true;
	self.deadline_ = 0;
}

void AirComposition::handleMediaEnded(void *data, calldata_t *call) noexcept
{
	auto &self = *static_cast<AirComposition *>(data);
	obs_source_t *source = sourceOf(call);
	const bool framed = obs_source_get_width(source) != 0;
	const std::lock_guard lock(self.mutex_);
	if (source != self.watchedMedia_) {
		return;
	}
	self.endedAt_ = os_gettime_ns();
	// A video taken off air ends late, from its own thread; only an end after it started
	// again counts.
	if (!self.started_) {
		return;
	}
	if (framed || !self.outroWatched_) {
		self.ended_ = true;
		return;
	}
	// The outro is stopped instead. Started again in the same tick, or with its file still to
	// open, it says the end of that stop later still, but ahead of its first frame.
	if (!std::exchange(self.blindEnd_, true)) {
		self.stillSince_ = 0;
	}
	if (!self.cutPending_) {
		self.probe_ = true;
	}
}

void AirComposition::noteEnd(Media &media, obs_source_t *source) noexcept
{
	// OBS's media source says it ended when it cannot open its file or decode any of it, and
	// is past time zero once it did. The time alone would not do: a sound whose first block is
	// cut off for the encoder's delay is back at zero at its end.
	if (obs_source_media_get_time(source) <= 0 && !media.heard && !showedPicture(source)) {
		media.gaveUp = true;
	}
	media.ended = true;
}

void AirComposition::noteMediaEnded(void *data, calldata_t *call) noexcept
{
	noteEnd(*static_cast<Media *>(data), sourceOf(call));
}

void AirComposition::noteHeard(void *data, obs_source_t *, const audio_data *, bool) noexcept
{
	static_cast<Media *>(data)->heard = true;
}

void AirComposition::noteWentOff(void *data, calldata_t *) noexcept
{
	static_cast<Media *>(data)->wentOff = true;
}

void AirComposition::handleTransitionStop(void *data, calldata_t *call) noexcept
{
	auto &self = *static_cast<AirComposition *>(data);
	obs_source_t *source = sourceOf(call);
	const std::lock_guard lock(self.mutex_);
	if (source == self.watchedTransition_) {
		self.stopped_ = true;
	}
}

} // namespace tapeloop::obs
