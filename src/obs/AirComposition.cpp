// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "obs/AirComposition.hpp"

#include "core/FileIo.hpp"

#include "obs/ReplayView.hpp"
#include "obs/SourceLookup.hpp"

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
// How often a video that started without telling its length is asked again.
constexpr uint64_t kProbeEvery = 250'000'000;
// How long going on air waits for a transition just made to read its settings and for
// a video of its own to open.
constexpr uint64_t kSettleWait = 300'000'000;

static_assert(kMaxAirChannel < MAX_CHANNELS);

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

// The scene of the user's with this UUID, if OBS has one.
OBSSourceAutoRelease userScene(const std::string &uuid)
{
	OBSSourceAutoRelease source = sourceByUuid(uuid.c_str());
	// The lookup finds private and removed sources too.
	if (source && (!obs_scene_from_source(source) || obs_obj_is_private(source) || obs_source_removed(source))) {
		source = nullptr;
	}
	return source;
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

} // namespace

AirComposition::AirComposition(obs_source_t *replay, ReplayStore &store, AirListener &listener)
	: composition_(replay),
	  store_(store),
	  listener_(listener)
{
	signal_handler_t *signals = obs_get_signal_handler();
	signal_handler_connect(signals, "channel_change", handleChannelChange, this);
	signal_handler_connect(signals, "source_remove", handleSourceRemove, this);
	obs_add_main_rendered_callback(handleRendered, this);
	obs_add_tick_callback(handleTick, this);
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

void AirComposition::setOverlays(const OverlaySettings &overlays)
{
	composition_.setOverlays(overlays);
	applyOverlays();
}

void AirComposition::prepare()
{
	applyMedia(true);
	remakeUnplayable(intro_);
	remakeUnplayable(outro_);
	for (const Media *media : {&intro_, &outro_}) {
		if (media->made.present() && !media->source) {
			blog(LOG_WARNING, "[tapeloop] %s %s, so the replay goes on air without %s",
			     media->made.path.c_str(),
			     media->missing ? "is missing or cannot be opened" : "is still being looked for",
			     media->name);
		}
	}
	applyTransitions();
	applyOverlays();
	awaitTransitions();
}

bool AirComposition::channelFree() const
{
	obs_source_t *current = obs_get_output_source(channel());
	const bool free = !current || current == onChannel_;
	obs_source_release(current);
	return free;
}

void AirComposition::show(AirPhase part)
{
	if (onChannel_ && !leaving_ && part == shown_) {
		return;
	}
	if (channelLost()) {
		listener_.wentOffAir();
		return;
	}
	if (part == AirPhase::Source) {
		if (!airedScene_) {
			airedScene_ = obs_weak_source_get_source(scene_);
		}
		// One that a way back still shows may have been removed since. The way back holds it
		// until it ends below.
		if (airedScene_ && obs_source_removed(airedScene_)) {
			obs_source_release(airedScene_);
			airedScene_ = nullptr;
		}
	}

	obs_source_t *target = partSource(part);
	// Watched before it goes on air, as a video says it started from the next tick on.
	const uint64_t now = os_gettime_ns();
	const AirMedia &media = part == AirPhase::Intro ? intro_.made : outro_.made;
	const bool video = part != AirPhase::Source && media.kind == AirMediaKind::Video;
	if (part == AirPhase::Source) {
		watch(nullptr, nullptr, 0);
	} else if (video) {
		watch(target, nullptr, now + kStartWait);
	} else {
		watch(nullptr, nullptr, now + nanoseconds(media.imageTime.count()));
	}

	if (!onChannel_ || leaving_) {
		if (video && (leaving_ || ticks_ < goneSeenAtTick_)) {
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
	} else if (onChannel_ == in_) {
		endTransition(in_, target);
	} else {
		takeChannel(target);
	}
	if (part != AirPhase::Source && airedScene_) {
		obs_source_release(airedScene_);
		airedScene_ = nullptr;
	}
	shown_ = part;
}

bool AirComposition::leave()
{
	if (!onChannel_ || channelLost()) {
		return false;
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
	// thread. The signals wait in the same way for a handler running now.
	obs_remove_tick_callback(handleTick, this);
	obs_remove_main_rendered_callback(handleRendered, this);
	signal_handler_t *signals = obs_get_signal_handler();
	signal_handler_disconnect(signals, "channel_change", handleChannelChange, this);
	signal_handler_disconnect(signals, "source_remove", handleSourceRemove, this);
	obs_weak_source_release(scene_);
	scene_ = nullptr;
	missingLogged_.clear();
	releaseTransition(in_);
	releaseTransition(out_);
	releaseMedia(intro_);
	releaseMedia(outro_);
	intro_.look.reset();
	outro_.look.reset();
	composition_.destroy();
	alive_.reset();
}

obs_source_t *AirComposition::partSource(AirPhase part) const noexcept
{
	switch (part) {
	case AirPhase::Intro:
		return intro_.source;
	case AirPhase::Source:
		return airedScene_ ? airedScene_ : composition_.source();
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

std::string AirComposition::missingIntro() const
{
	return !destroyed_ && intro_.missing ? intro_.made.path : std::string();
}

std::string AirComposition::missingOutro() const
{
	return !destroyed_ && outro_.missing ? outro_.made.path : std::string();
}

std::string AirComposition::missingScene() const
{
	const OverlaySettings &overlays = composition_.overlays();
	// Asked of OBS rather than of scene_: the scene may have come back, or been picked
	// while a replay is on air, since it was last looked up.
	if (destroyed_ || overlays.mode != OverlayMode::Scene || userScene(overlays.scene.uuid)) {
		return {};
	}
	return overlays.scene.name.empty() ? overlays.scene.uuid : overlays.scene.name;
}

std::string AirComposition::sceneWithoutReplay() const
{
	const OverlaySettings &overlays = composition_.overlays();
	if (destroyed_ || overlays.mode != OverlayMode::Scene) {
		return {};
	}
	const OBSSourceAutoRelease scene = userScene(overlays.scene.uuid);
	if (!scene || showsReplayView(scene)) {
		return {};
	}
	// It may have been renamed since it was chosen.
	const char *name = obs_source_get_name(scene);
	return name && *name ? name : overlays.scene.uuid;
}

std::string AirComposition::unplayableIntro() const
{
	return !destroyed_ && intro_.unplayable ? intro_.made.path : std::string();
}

std::string AirComposition::unplayableOutro() const
{
	return !destroyed_ && outro_.unplayable ? outro_.made.path : std::string();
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
	if (!wanted.present() || (media.source && !media.unplayable)) {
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
	if (again && !media.look && (!media.source || media.unplayable)) {
		media.look = store_.lookFor(pathFromUtf8(wanted.path));
	}
}

void AirComposition::makeMedia(Media &media)
{
	const bool video = media.made.kind == AirMediaKind::Video;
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
		obs_data_set_bool(settings, "restart_on_activate", true);
		obs_data_set_bool(settings, "clear_on_media_end", false);
		obs_data_set_bool(settings, "close_when_inactive", false);
	} else {
		obs_data_set_string(settings, "file", media.made.path.c_str());
	}
	media.pictureless = false;
	media.ended = false;
	media.source = obs_source_create_private(id, media.name, settings);
	if (media.source && video) {
		signal_handler_t *signals = obs_source_get_signal_handler(media.source);
		signal_handler_connect(signals, "media_started", handleMediaStarted, this);
		signal_handler_connect(signals, "media_ended", handleMediaEnded, this);
		signal_handler_connect(signals, "media_ended", noteMediaEnded, &media);
		// It opens its file on a thread of its own, and may have given up on it already.
		if (obs_source_media_get_state(media.source) == OBS_MEDIA_STATE_ENDED) {
			media.ended = true;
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
	signal_handler_disconnect(signals, "media_ended", handleMediaEnded, this);
	signal_handler_disconnect(signals, "media_ended", noteMediaEnded, &media);
	obs_source_release(media.source);
	media.source = nullptr;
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

void AirComposition::remakeUnplayable(Media &media)
{
	if (destroyed_ || onChannel_ || !media.unplayable) {
		return;
	}
	// OBS's media source says it ended when it cannot open its file, and is past time zero
	// once it decoded anything. One that did neither is still opening, and one past zero only
	// since its time on air opened late: made again, either would start over.
	if (!media.pictureless && (!media.ended || obs_source_media_get_time(media.source) > 0)) {
		return;
	}
	releaseMedia(media);
	makeMedia(media);
	media.missing = !media.source;
	media.unplayable = media.source != nullptr;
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
	if (!media || showedPicture(media->source)) {
		return;
	}
	media->unplayable = true;
	media->pictureless = obs_source_media_get_time(media->source) > 0;
	blog(LOG_WARNING, "[tapeloop] %s could not be played, so the %s showed nothing", media->made.path.c_str(),
	     media->name);
}

void AirComposition::applyOverlays()
{
	if (destroyed_ || onChannel_) {
		return;
	}
	composition_.apply();
	applyScene();
}

void AirComposition::applyScene()
{
	const OverlaySettings &overlays = composition_.overlays();
	OBSSourceAutoRelease wanted;
	if (overlays.mode == OverlayMode::Scene) {
		wanted = userScene(overlays.scene.uuid);
	}
	if (wanted && obs_weak_source_references_source(scene_, wanted)) {
		return;
	}
	obs_weak_source_release(scene_);
	scene_ = wanted ? obs_source_get_weak_source(wanted) : nullptr;
	const std::string missing = missingScene();
	if (!missing.empty() && missing != missingLogged_) {
		blog(LOG_WARNING, "[tapeloop] The scene %s is not there, so the replay goes on air with its overlays",
		     missing.c_str());
	}
	missingLogged_ = missing;
}

void AirComposition::dropRemovedScene()
{
	if (airedScene_ && obs_source_removed(airedScene_)) {
		blog(LOG_INFO, "[tapeloop] The scene on air was removed, so the replay is off air");
		offAir(true);
		listener_.wentOffAir();
		return;
	}
	if (!destroyed_ && !onChannel_) {
		applyScene();
	}
}

uint32_t AirComposition::channel() const noexcept
{
	if (onChannel_) {
		return channel_;
	}
	return isAirChannel(settings_.channel) ? settings_.channel : kDefaultAirChannel;
}

bool AirComposition::holdsChannel() const
{
	obs_source_t *current = obs_get_output_source(channel());
	const bool held = current && current == onChannel_;
	obs_source_release(current);
	return held;
}

bool AirComposition::channelLost()
{
	obs_source_t *current = obs_get_output_source(channel());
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
	const uint32_t channel = this->channel();
	{
		const std::lock_guard lock(mutex_);
		expected_ = source;
		channel_ = channel;
		onAir_ = true;
	}
	armed_.store(true, std::memory_order_relaxed);
	onChannel_ = source;
	obs_set_output_source(channel, source);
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
	if (Media *leaving = videoOnAir(); leaving && leaving->unplayable && showedPicture(leaving->source)) {
		leaving->unplayable = false;
	}
	const std::lock_guard lock(mutex_);
	++watch_;
	watchedMedia_ = media;
	started_ = false;
	startedAt_ = 0;
	probe_ = false;
	ended_ = false;
	watchedTransition_ = transition;
	stopped_ = false;
	deadline_ = deadline;
	reprobe_ = false;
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
		obs_set_output_source(channel_, nullptr);
	}
	onChannel_ = nullptr;
	if (in_) {
		endTransition(in_, nullptr);
	}
	if (out_) {
		endTransition(out_, nullptr);
	}
	if (wasOnAir) {
		// Read once the parts are let go. A tick reaches this callback before the sources,
		// so a source pass that saw them go has run only after the second.
		goneSeenAtTick_ = ticks_ + 2;
	}
	obs_source_release(airedScene_);
	airedScene_ = nullptr;
	shown_ = AirPhase::Live;
	leaving_ = false;
	applyMedia(!closing);
	applyOverlays();
}

void AirComposition::onTask(const Task &task)
{
	if (task.removed) {
		dropRemovedScene();
	}
	// The channel's signal may come from anywhere, so it is checked against the channel.
	if (task.lost && onChannel_ && channelLost()) {
		listener_.wentOffAir();
		return;
	}
	if (task.watch != watch_) {
		return;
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
	const uint64_t now = os_gettime_ns();
	const std::lock_guard lock(mutex_);
	if (!started_) {
		return;
	}
	if (length > 0) {
		deadline_ = startedAt_ + nanoseconds(length) + kEndSlack;
	} else if (time > 0) {
		// It plays without a length to go by, so only its end ends it.
		deadline_ = 0;
	} else if (now < startedAt_ + kStartWait) {
		deadline_ = now + kProbeEvery;
		reprobe_ = true;
		return;
	} else {
		// Nothing came of it: a file it cannot read starts all the same.
		deadline_ = now;
	}
	reprobe_ = false;
}

void AirComposition::handleTick(void *data, float) noexcept
{
	auto &self = *static_cast<AirComposition *>(data);
	++self.ticks_;
	// Of the tick before, should libobs have drawn no pass since.
	self.handOver();
	const bool removed = self.sceneRemoved_.load();
	if (!self.armed_.load(std::memory_order_relaxed) && !removed) {
		return;
	}
	const uint64_t now = os_gettime_ns();
	std::unique_ptr<Task> task;
	{
		const std::lock_guard lock(self.mutex_);
		const bool due = self.deadline_ != 0 && now >= self.deadline_;
		const bool probe = self.probe_ || (due && self.reprobe_);
		const bool ended = self.ended_ || self.stopped_ || (due && !self.reprobe_);
		if (!self.lost_ && !probe && !ended && !removed) {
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
		made->removed = self.sceneRemoved_.exchange(false);
		made->lost = std::exchange(self.lost_, false);
		made->probe = probe;
		made->ended = ended;
		task = std::move(made);
		self.probe_ = false;
		if (due) {
			self.deadline_ = 0;
			self.reprobe_ = false;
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
	const long long channel = calldata_int(call, "channel");
	auto &self = *static_cast<AirComposition *>(data);
	obs_source_t *source = sourceOf(call);
	const std::lock_guard lock(self.mutex_);
	if (self.onAir_ && channel == self.channel_ && source != self.expected_) {
		self.lost_ = true;
	}
}

void AirComposition::handleMediaStarted(void *data, calldata_t *call) noexcept
{
	auto &self = *static_cast<AirComposition *>(data);
	obs_source_t *source = sourceOf(call);
	const uint64_t now = os_gettime_ns();
	const std::lock_guard lock(self.mutex_);
	if (source != self.watchedMedia_ || self.started_) {
		return;
	}
	self.started_ = true;
	self.startedAt_ = now;
	self.probe_ = true;
	self.deadline_ = 0;
}

void AirComposition::handleMediaEnded(void *data, calldata_t *call) noexcept
{
	auto &self = *static_cast<AirComposition *>(data);
	obs_source_t *source = sourceOf(call);
	const std::lock_guard lock(self.mutex_);
	// A video taken off air ends late, from its own thread; only an end after it started
	// again counts.
	if (source == self.watchedMedia_ && self.started_) {
		self.ended_ = true;
	}
}

void AirComposition::noteMediaEnded(void *data, calldata_t *) noexcept
{
	static_cast<Media *>(data)->ended = true;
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

void AirComposition::handleSourceRemove(void *data, calldata_t *call) noexcept
{
	// Only a scene can be the one the scene mode shows. Which one it is, is for the UI
	// thread to tell.
	if (!obs_scene_from_source(sourceOf(call))) {
		return;
	}
	// OBS runs a task that its UI thread queues for itself at once, and may have its list of
	// scenes locked here, which a draw can wait for while it has the graphics that going off
	// air may take.
	static_cast<AirComposition *>(data)->sceneRemoved_ = true;
}

} // namespace tapeloop::obs
