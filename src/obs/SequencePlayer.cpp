// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "obs/SequencePlayer.hpp"

#include "core/GopReader.hpp"
#include "core/ReplayWriter.hpp"
#include "core/Text.hpp"
#include "obs/AirAudio.hpp"
#include "obs/ProgramMuter.hpp"
#include "obs/ReplaySource.hpp"

#include <media-io/audio-io.h>
#include <util/base.h>
#include <util/platform.h>

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <new>
#include <optional>
#include <unordered_set>
#include <utility>

namespace tapeloop::obs {

static_assert(kAllReplayTracks == (1U << MAX_AUDIO_MIXES) - 1);

namespace {

// How much longer than OBS buffers its audio the end of a replay's sound may take, before the
// replay leaves the air without it.
constexpr uint64_t kSoundSlack = 2'000'000'000;

std::string lowered(std::string_view name)
{
	std::string lower(name);
	std::transform(lower.begin(), lower.end(), lower.begin(),
		       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
	return lower;
}

std::shared_ptr<const ReplayFiles> filesOf(const Replay &replay, const std::shared_ptr<const ReplayIndex> &index)
{
	if (replay.files) {
		return replay.files;
	}
	// Found on disk, or let go of by the buffers: whatever files it has are known.
	auto own = std::make_shared<ReplayFiles>();
	if (!replay.manifest.empty()) {
		own->set(replay.manifest, index);
	}
	return own;
}

const StoredSource *sourceIn(const ReplayIndex &index, std::string_view key) noexcept
{
	const auto found = std::find_if(index.sources.begin(), index.sources.end(),
					[&](const StoredSource &source) { return source.key == key; });
	return found == index.sources.end() ? nullptr : &*found;
}

size_t framesOf(const StoredSource &source)
{
	return static_cast<size_t>(
		std::count_if(source.frameTimes.begin(), source.frameTimes.end(),
			      [&](Nanoseconds time) { return time >= source.in && time <= source.out; }));
}

// The sources with at least two frames, by name. One without a key cannot be in the
// sequence, and of several with one key load() plays the first. A damaged or crafted file
// can have longer names than the writer stores, too long to compare on every refresh of
// the dock, and so many sources that lowering their names at each comparison of the sort
// would hold up the UI for seconds.
std::vector<ReplaySource> playableOf(const ReplayIndex &index)
{
	struct Named {
		std::string lower;
		ReplaySource source;
	};
	std::vector<Named> named;
	std::unordered_set<std::string_view> keys;
	for (const StoredSource &source : index.sources) {
		if (!source.key.empty() && keys.insert(source.key).second && framesOf(source) >= 2) {
			const std::string_view name = utf8Prefix(source.name, kMaxSourceNameBytes);
			named.push_back({lowered(name), {source.key, std::string(name)}});
		}
	}
	std::stable_sort(named.begin(), named.end(), [](const Named &a, const Named &b) { return a.lower < b.lower; });
	std::vector<ReplaySource> playable;
	playable.reserve(named.size());
	for (Named &entry : named) {
		playable.push_back(std::move(entry.source));
	}
	return playable;
}

} // namespace

SequencePlayer::SequencePlayer(const ReplayLibrary &library, ReplayStore &store)
	: library_(library),
	  store_(store),
	  source_(createReplaySource("Tapeloop replay")),
	  air_(source_, store, *this),
	  seenReads_(store.readsDone())
{
	if (source_) {
		player_ = replayPlayer(source_);
	}
	obs_add_main_rendered_callback(handleRendered, this);
	obs_add_tick_callback(handleTick, this);
}

SequencePlayer::~SequencePlayer()
{
	// Each waits for a tick or a pass running now, after which nothing is handed over.
	obs_remove_tick_callback(handleTick, this);
	obs_remove_main_rendered_callback(handleRendered, this);
	alive_.reset();
	if (source_) {
		obs_source_release(source_);
	}
}

void SequencePlayer::setEntries(std::vector<SequenceEntry> entries)
{
	keepRate();
	state_.setEntries(std::move(entries));
	follow();
}

bool SequencePlayer::move(size_t from, size_t to)
{
	const bool moved = state_.move(from, to);
	follow();
	return moved;
}

bool SequencePlayer::setShown(std::string_view sourceKey, bool shown)
{
	keepRate();
	const bool known = state_.setShown(sourceKey, shown);
	follow();
	return known;
}

bool SequencePlayer::putOnAir(uint64_t id)
{
	if (!goOnAir(id)) {
		return false;
	}
	programReturns();
	return true;
}

bool SequencePlayer::goOnAir(uint64_t id)
{
	refusal_ = AirRefusal::None;
	silence_ = AirSilence::None;
	const Replay *replay = library_.find(id);
	if (closed_) {
		return false;
	}
	if (state_.phase() != AirPhase::Live) {
		refusal_ = AirRefusal::AlreadyOnAir;
		blog(LOG_INFO, "[tapeloop] A replay is already on air, so replay %llu does not go on air",
		     static_cast<unsigned long long>(id));
		return false;
	}
	if (!replay) {
		return false;
	}
	// Stands until the replay is on air or a better reason is found, so that a failure that
	// throws on the way is not silent.
	refusal_ = AirRefusal::CannotPlay;
	if (!player_) {
		blog(LOG_WARNING, "[tapeloop] The replay player could not be made, so replay %llu cannot go on air",
		     static_cast<unsigned long long>(id));
		return false;
	}
	if (replay->state == ReplayState::Damaged) {
		refusal_ = AirRefusal::Damaged;
		blog(LOG_WARNING, "[tapeloop] Replay %llu is damaged, so it cannot go on air",
		     static_cast<unsigned long long>(id));
		return false;
	}
	if (!air_.channelFree()) {
		refuseChannel(id);
		return false;
	}
	lookAhead();
	const bool ahead = ahead_.replay == id;
	std::shared_ptr<const ReplayIndex> index = ahead ? ahead_.index : replay->index;
	if (!index) {
		if (!ahead) {
			refusal_ = AirRefusal::Unreadable;
			blog(LOG_WARNING, "[tapeloop] Replay %llu cannot be read, so it cannot go on air",
			     static_cast<unsigned long long>(id));
			return false;
		}
		if (ahead_.failed) {
			// Whoever asks again may have brought the file back.
			if (!ahead_.read) {
				ahead_.read = store_.readIndex(replay->manifest);
			}
			refusal_ = AirRefusal::Unreadable;
			blog(LOG_WARNING,
			     "[tapeloop] Replay %llu could not be read, so it does not go on air; reading it again",
			     static_cast<unsigned long long>(id));
			return false;
		}
		refusal_ = AirRefusal::NotReady;
		blog(LOG_INFO, "[tapeloop] Replay %llu is still being read, so it does not go on air",
		     static_cast<unsigned long long>(id));
		return false;
	}
	std::shared_ptr<const ReplayFiles> files = ahead ? ahead_.files : filesOf(*replay, index);
	// Copied before the replay starts, since running out of memory after that would leave it
	// partly on air.
	std::vector<std::vector<std::weak_ptr<const Gop>>> live = ahead ? ahead_.live : replay->live;
	std::vector<std::vector<LiveAudioBlock>> liveAudio = ahead ? ahead_.liveAudio : replay->liveAudio;
	// Read before anything changes the list, whose first source the cue follows.
	const bool carry = cued_ == id && clip_ != 0;
	const int32_t cuedRate = carry ? std::abs(player_->rateAhead()) : 0;

	std::vector<ReplaySource> playable = playableOf(*index);
	std::vector<std::string> sources;
	std::vector<SequenceEntry> joining;
	for (const ReplaySource &source : playable) {
		sources.push_back(source.key);
		if (!state_.sequence().indexOf(source.key)) {
			joining.push_back({source.key, true});
		}
	}
	if (!joining.empty()) {
		const std::span<const SequenceEntry> listed = state_.sequence().entries();
		std::vector<SequenceEntry> entries(listed.begin(), listed.end());
		entries.insert(entries.end(), joining.begin(), joining.end());
		state_.setEntries(std::move(entries));
	}
	air_.prepare();
	state_.setConfig({air_.hasIntro(), air_.hasOutro()});
	if (!state_.start(std::move(sources))) {
		blog(LOG_WARNING,
		     "[tapeloop] No shown source of replay %llu has anything to play, so it cannot go on air",
		     static_cast<unsigned long long>(id));
		return false;
	}
	if (carry) {
		state_.setRate(cuedRate);
		carriedClip_ = clip_;
		carriedSource_ = std::move(cuedSource_);
		// It goes on from here once its source is on air, after the intro if there is one.
		player_->pause();
	}
	cued_ = 0;
	cuedSource_.clear();
	replay_ = id;
	files_ = std::move(files);
	index_ = std::move(index);
	live_ = std::move(live);
	liveAudio_ = std::move(liveAudio);
	playable_ = std::move(playable);
	anyLoaded_ = false;
	airAudioOn_ = false;
	airMode_.reset();
	follow();
	// The look above can be a transition's wait old. Whoever took the channel since has the
	// replay off air by the next pass at the latest, and only this press can say why.
	if (!air_.channelFree()) {
		refuseChannel(id);
		return false;
	}
	if (state_.phase() == AirPhase::Live) {
		return false;
	}
	refusal_ = AirRefusal::None;
	return true;
}

AirRefusal SequencePlayer::airRefusal() const noexcept
{
	// Looked at here, since a replay leaves the air in more than one way.
	return refusal_ == AirRefusal::AlreadyOnAir && state_.phase() == AirPhase::Live ? AirRefusal::None : refusal_;
}

AirSilence SequencePlayer::airSilence() const noexcept
{
	// With the audio turned off the player still knows what it could not play.
	if (silence_ != AirSilence::None || !airAudioOn() || !anyLoaded_) {
		return silence_;
	}
	// The numbers of the clips only grow, and those of the replay before are lower: its audio can
	// still be read as it ends.
	return player_->unplayableAudioClip() >= firstClip_ ? AirSilence::UnplayablePart : AirSilence::None;
}

void SequencePlayer::refuseChannel(uint64_t id)
{
	refusal_ = AirRefusal::ChannelBusy;
	blog(LOG_WARNING, "[tapeloop] Another source is on the replay's channel, so replay %llu cannot go on air",
	     static_cast<unsigned long long>(id));
}

void SequencePlayer::muteProgram() noexcept
{
	if (muter_ && air_.onAir() && !air_.leaving()) {
		muter_->start();
	}
}

bool SequencePlayer::putOnAirWithAudio(uint64_t id, AirAudioMode usual, AirAudio &audio)
{
	if (!goOnAir(id)) {
		return false;
	}
	if (!playAirAudio(usual, audio)) {
		programReturns();
	}
	return true;
}

void SequencePlayer::toggleAirAudio(AirAudioMode usual, AirAudio &audio) noexcept
{
	if (state_.phase() == AirPhase::Live) {
		return;
	}
	// One would hide what this press finds.
	refusal_ = AirRefusal::None;
	if (airAudioOn_) {
		airAudioOn_ = false;
		stopAudio();
		programReturns();
	} else {
		playAirAudio(usual, audio);
	}
}

bool SequencePlayer::playAirAudio(AirAudioMode usual, AirAudio &audio) noexcept
{
	silence_ = audio.missing(hasAudio());
	if (silence_ != AirSilence::None) {
		return false;
	}
	const bool again = airMode_.has_value();
	if (!again) {
		airMode_ = choice_.orElse(usual);
		choice_.forget();
	}
	// Muted first, so that the program is not heard under the replay's first samples.
	if (*airMode_ != AirAudioMode::MuteProgram) {
		programReturns();
	} else if (!again) {
		muteProgram();
	} else if (muter_) {
		muter_->resume();
	}
	air_.shortenStartWait();
	audio.play();
	airAudioOn_ = true;
	return true;
}

bool SequencePlayer::hasAudio() const noexcept
{
	const ReplaySequence &sequence = state_.sequence();
	return std::ranges::any_of(playable_, [&](const ReplaySource &played) {
		const std::optional<size_t> entry = sequence.indexOf(played.key);
		if (!entry || !sequence.entries()[*entry].shown) {
			return false;
		}
		// The blocks are looked at before the files: the store holds them until it has set those.
		const auto index = static_cast<size_t>(sourceIn(*index_, played.key) - index_->sources.data());
		if (index < liveAudio_.size() && std::ranges::any_of(liveAudio_[index], [](const LiveAudioBlock &live) {
			    return !live.block.expired();
		    })) {
			return true;
		}
		const std::shared_ptr<const ReplayFiles::Files> written = files_->get();
		const StoredSource *stored = written ? sourceIn(*written->index, played.key) : nullptr;
		return stored &&
		       std::ranges::any_of(stored->gops, [](const StoredGop &gop) { return gop.audioSize != 0; });
	});
}

void SequencePlayer::takeOffAir()
{
	state_.cutShort();
	follow();
}

void SequencePlayer::skip()
{
	if (state_.phase() == AirPhase::Live) {
		return;
	}
	keepRate();
	state_.ended(state_.token());
	follow();
}

void SequencePlayer::startAudio(float gain, bool slowMotion) noexcept
{
	const AirPhase phase = state_.phase();
	if (phase != AirPhase::Intro && phase != AirPhase::Source) {
		return;
	}
	if (soundDeadline_ != 0) {
		audioAhead_ = {gain, slowMotion};
	} else {
		player_->startAudio(gain, slowMotion);
	}
}

void SequencePlayer::stopAudio() noexcept
{
	audioAhead_.reset();
	if (player_) {
		player_->stopAudio();
	}
}

void SequencePlayer::programWentBlack()
{
	air_.cut();
	wentOffAir();
}

void SequencePlayer::close()
{
	closed_ = true;
	refusal_ = AirRefusal::None;
	silence_ = AirSilence::None;
	choice_.forget();
	// Off air first, so that nothing below shows the outro or starts the way back.
	air_.cut(true);
	// cutShort() goes to the outro when there is one; cut short again, the replay is live.
	while (state_.phase() != AirPhase::Live) {
		state_.cutShort();
	}
	state_.setEntries({});
	follow();
	uncue();
	ahead_ = {};
	// The last frame a way back under way kept loaded goes too.
	unloadClip();
}

void SequencePlayer::destroyAir()
{
	destroyed_ = true;
	try {
		close();
	} catch (...) {
		// What the composition made still goes before the modules it came from, and whoever
		// called this is told.
		air_.destroy();
		throw;
	}
	air_.destroy();
}

bool SequencePlayer::awaitSound() noexcept
{
	if (!player_) {
		return false;
	}
	if (state_.phase() != AirPhase::Intro) {
		audioAhead_.reset();
	}
	player_->stopAudio();
	uint64_t deadline = soundDeadline_;
	const uint64_t now = os_gettime_ns();
	if (deadline == 0) {
		obs_audio_info2 audio = {};
		obs_get_audio_info2(&audio);
		deadline = now + audio.max_buffering_ms * uint64_t{1'000'000} + kSoundSlack;
	}
	const bool waits = air_.shown() == AirPhase::Source && now < deadline && !soundOver();
	soundDeadline_ = waits ? deadline : 0;
	return waits;
}

bool SequencePlayer::soundOver() const noexcept
{
	const std::optional<Nanoseconds> end = player_->audioEnd();
	if (!end || *end == Nanoseconds::min()) {
		return end.has_value();
	}
	// OBS mixes behind the frames, by as much as it buffers its audio, and drops what a source
	// has left once it leaves the program. A source is pending when there is nothing left of
	// it to mix.
	return static_cast<int64_t>(obs_get_video_frame_time()) >= end->count() && obs_source_audio_pending(source_);
}

void SequencePlayer::follow()
{
	while (state_.token() != token_) {
		if (state_.phase() == AirPhase::Source) {
			soundDeadline_ = 0;
		} else if (awaitSound()) {
			watching_.store(false, std::memory_order_relaxed);
			return;
		}
		const uint64_t token = state_.token();
		token_ = token;
		const AirPhase phase = state_.phase();
		if (phase == AirPhase::Source) {
			if (carriedClip_ != 0 && state_.source() == carriedSource_) {
				clip_ = carriedClip_;
				player_->setRate(state_.rate());
				player_->play();
			} else {
				clip_ = play(state_.source());
			}
			carriedClip_ = 0;
			carriedSource_.clear();
			if (clip_ != 0) {
				startAudioAhead();
				if (!anyLoaded_) {
					firstClip_ = clip_;
				}
				anyLoaded_ = true;
				watching_.store(true, std::memory_order_relaxed);
				air_.show(phase);
				return;
			}
			// A source that cannot play ends at once, and the next one gets its turn.
			state_.ended(token_);
			if (!anyLoaded_ && state_.phase() != AirPhase::Source) {
				// An outro would follow a replay that showed nothing.
				state_.cutShort();
				refusal_ = AirRefusal::CannotPlay;
				blog(LOG_WARNING,
				     "[tapeloop] No shown source of replay %llu could be loaded, so it was not shown",
				     static_cast<unsigned long long>(replay_));
			}
			continue;
		}
		watching_.store(false, std::memory_order_relaxed);
		clip_ = 0;
		if (phase == AirPhase::Live) {
			carriedClip_ = 0;
			carriedSource_.clear();
			// The way back fades out the last frame of the replay, which stays loaded until
			// wentOffAir().
			if (!air_.leave()) {
				unloadClip();
			}
			replay_ = 0;
			files_.reset();
			index_.reset();
			live_.clear();
			liveAudio_.clear();
			continue;
		}
		air_.show(phase);
		// A channel another source took has show() run wentOffAir(), which followed the
		// sequence back to live and cued the current replay, so nothing here is left to do.
		if (token_ != token) {
			continue;
		}
		if (phase == AirPhase::Intro) {
			continue;
		}
		carriedClip_ = 0;
		carriedSource_.clear();
		unloadClip();
	}
	if (state_.phase() == AirPhase::Live) {
		cueCurrent();
	} else if (state_.phase() == AirPhase::Intro) {
		carryFirst();
		startAudioAhead();
	}
}

void SequencePlayer::startAudioAhead() noexcept
{
	if (audioAhead_) {
		player_->startAudio(audioAhead_->gain, audioAhead_->slowMotion);
		audioAhead_.reset();
	}
}

void SequencePlayer::carryFirst() noexcept
{
	const std::string_view first = state_.afterIntro();
	if (first.empty() || (carriedClip_ != 0 && first == carriedSource_)) {
		return;
	}
	std::string source;
	try {
		source = first;
	} catch (const std::bad_alloc &) {
		// It is loaded once the intro ends.
		return;
	}
	carriedClip_ = load(source);
	carriedSource_ = std::move(source);
	if (carriedClip_ != 0) {
		player_->setRate(state_.rate());
	} else {
		unloadClip();
	}
}

void SequencePlayer::lookAhead()
{
	const uint64_t id = library_.current();
	const Replay *replay = library_.find(id);
	// A replay that was not saved has nothing left once the buffers let go of it.
	const bool readable = replay && replay->state != ReplayState::Damaged &&
			      (replay->index || !replay->manifest.empty());
	if (!readable || ahead_.replay != id) {
		ahead_ = {};
		if (refusal_ == AirRefusal::NotReady) {
			refusal_ = AirRefusal::None;
		}
		if (!readable) {
			return;
		}
		ahead_.replay = id;
	}
	if (ahead_.index || (ahead_.failed && !ahead_.read)) {
		return;
	}
	std::shared_ptr<const ReplayIndex> index = replay->index;
	if (!index) {
		if (!ahead_.read) {
			ahead_.read = store_.readIndex(replay->manifest);
			return;
		}
		if (!ahead_.read->done()) {
			return;
		}
		index = ahead_.read->index();
	}
	if (index) {
		ahead_.files = filesOf(*replay, index);
		ahead_.live = replay->live;
		ahead_.liveAudio = replay->liveAudio;
	}
	const bool refused = refusal_ == AirRefusal::NotReady || (ahead_.failed && refusal_ == AirRefusal::Unreadable);
	ahead_.read.reset();
	ahead_.index = std::move(index);
	ahead_.failed = !ahead_.index;
	if (ahead_.failed) {
		blog(LOG_WARNING, "[tapeloop] Replay %llu cannot be read, so it cannot go on air",
		     static_cast<unsigned long long>(id));
	}
	if (refused) {
		refusal_ = ahead_.failed ? AirRefusal::Unreadable : AirRefusal::None;
	}
}

void SequencePlayer::cueCurrent()
{
	if (closed_ || !player_) {
		return;
	}
	lookAhead();
	// Until the way back is over the replay source still shows the last replay.
	if (state_.phase() != AirPhase::Live || leaving()) {
		return;
	}
	const uint64_t id = library_.current();
	const Replay *replay = library_.find(id);
	if (!replay || replay->state == ReplayState::Damaged) {
		uncue();
		return;
	}
	if (id != replay_) {
		uncue();
		if (!ahead_.index) {
			return;
		}
		live_ = ahead_.live;
		liveAudio_ = ahead_.liveAudio;
		files_ = ahead_.files;
		index_ = ahead_.index;
		playable_ = playableOf(*index_);
		// Last, so that a replay is looked at again after a failure on the way.
		replay_ = id;
	}
	std::optional<std::string> first = firstShown();
	if (!first) {
		unloadCue();
		return;
	}
	if (cued_ == id && *first == cuedSource_) {
		return;
	}
	const uint64_t clip = load(*first);
	if (clip == 0) {
		unloadCue();
		return;
	}
	// A replay plays at real time until someone changes it, whatever the one before had.
	player_->setRate(1000);
	cued_ = id;
	cuedSource_ = std::move(*first);
	clip_ = clip;
	watching_.store(true, std::memory_order_relaxed);
}

std::span<const ReplaySource> SequencePlayer::replaySources() const noexcept
{
	// One that was not saved stays cued once the buffers let go of it, though it can no longer
	// go on air.
	if (state_.phase() == AirPhase::Live && !leaving() && replay_ != ahead_.replay) {
		return {};
	}
	return playable_;
}

void SequencePlayer::unloadCue() noexcept
{
	if (cued_ != 0) {
		unloadClip();
	}
	cued_ = 0;
	cuedSource_.clear();
	clip_ = 0;
	watching_.store(false, std::memory_order_relaxed);
}

void SequencePlayer::uncue() noexcept
{
	unloadCue();
	replay_ = 0;
	files_.reset();
	index_.reset();
	live_.clear();
	liveAudio_.clear();
	playable_.clear();
}

std::optional<std::string> SequencePlayer::firstShown() const
{
	std::vector<std::string> available;
	const ReplaySource *joining = nullptr;
	for (const ReplaySource &source : playable_) {
		available.push_back(source.key);
		if (!joining && !state_.sequence().indexOf(source.key)) {
			joining = &source;
		}
	}
	std::sort(available.begin(), available.end());
	if (const std::optional<size_t> first = state_.sequence().nextShown(0, available)) {
		return state_.sequence().entries()[*first].sourceKey;
	}
	// Sources the list does not have join it shown, by name, once the replay goes on air.
	if (joining) {
		return joining->key;
	}
	return std::nullopt;
}

uint64_t SequencePlayer::load(std::string_view sourceKey, UntilReady untilReady)
{
	if (!player_ || !index_ || !files_) {
		return 0;
	}
	for (size_t i = 0; i < index_->sources.size(); ++i) {
		const StoredSource &source = index_->sources[i];
		if (source.key != sourceKey) {
			continue;
		}
		std::unique_ptr<GopSource> gops;
		LoadedClip loading;
		try {
			loading.replay = replay_;
			loading.files = files_;
			loading.source = source.key;
			if (i < live_.size()) {
				loading.live = live_[i];
			}
			gops = std::make_unique<StoredGops>(files_, source, loading.live, kDefaultGopCacheBytes,
							    i < liveAudio_.size() ? liveAudio_[i]
										  : std::vector<LiveAudioBlock>());
		} catch (const std::bad_alloc &) {
			return 0;
		}
		const uint64_t clip = player_->load(std::move(gops), untilReady);
		if (clip != 0) {
			loaded_ = std::move(loading);
		}
		return clip;
	}
	return 0;
}

void SequencePlayer::unloadClip() noexcept
{
	if (player_) {
		player_->load(nullptr);
	}
	loaded_ = {};
}

uint64_t SequencePlayer::playbackBytes() const
{
	const std::shared_ptr<const ReplayFiles::Files> written = loaded_.files ? loaded_.files->get() : nullptr;
	const StoredSource *stored = written ? sourceIn(*written->index, loaded_.source) : nullptr;
	return tapeloop::playbackBytes(stored ? std::span<const StoredGop>(stored->gops) : std::span<const StoredGop>(),
				       loaded_.live) +
	       (player_ ? player_->audioBytes() : 0);
}

uint64_t SequencePlayer::play(std::string_view sourceKey)
{
	// With a source of this replay on air already, its last picture stays until this one
	// has one to show, or the program would show through. The first source has none before
	// it but those of whatever was loaded last, which must not show again.
	const bool following = air_.shown() == AirPhase::Source;
	const uint64_t clip = load(sourceKey, following ? UntilReady::HoldPicture : UntilReady::DrawNothing);
	if (clip != 0) {
		// The player keeps the speed and direction of the clip before; the sequence
		// always plays forward.
		player_->setRate(state_.rate());
		player_->play();
	}
	return clip;
}

void SequencePlayer::keepRate() noexcept
{
	if (state_.phase() != AirPhase::Source || !player_) {
		return;
	}
	// The speed given since the last tick counts: the next clip is loaded before that
	// speed would show in the player's state.
	state_.setRate(std::abs(player_->rateAhead()));
}

void SequencePlayer::onEnded(uint64_t clip)
{
	if (state_.phase() != AirPhase::Source || clip != clip_) {
		return;
	}
	const PlayerState now = player_->state();
	if (now.clip != clip || !now.ended) {
		return;
	}
	keepRate();
	state_.ended(token_);
	follow();
}

void SequencePlayer::partEnded()
{
	state_.ended(token_);
	follow();
}

void SequencePlayer::programReturns() noexcept
{
	if (muter_) {
		muter_->restore();
	}
}

void SequencePlayer::wentOffAir()
{
	if (state_.phase() == AirPhase::Live && soundDeadline_ == 0) {
		// The way back is over, or the program went black with nothing on air and the cue
		// stays.
		if (cued_ == 0) {
			unloadClip();
		}
		cueCurrent();
		return;
	}
	// Another source took the channel, or the program went black: the replay is over, with
	// nothing more to show and no one to wait for the end of its sound.
	keepRate();
	while (state_.phase() != AirPhase::Live) {
		state_.cutShort();
	}
	follow();
}

void SequencePlayer::onRead()
{
	air_.takeLooks();
	cueCurrent();
}

bool SequencePlayer::queue(obs_task_t run, uint64_t clip) noexcept
{
	std::unique_ptr<Task> task(new (std::nothrow) Task);
	if (!task) {
		return false;
	}
	task->alive = alive_;
	task->player = this;
	task->clip = clip;
	obs_queue_task(OBS_TASK_UI, run, task.release(), false);
	return true;
}

void SequencePlayer::handleTick(void *data, float) noexcept
{
	// Ticks run before the sources', so this sees the state of the frame before.
	auto &self = *static_cast<SequencePlayer *>(data);
	// Of the tick before, should libobs have drawn no pass since.
	self.handOver();
	// Nothing on air changes for a read, so this one does not wait for the pass.
	const uint64_t reads = self.store_.readsDone();
	if (reads != self.seenReads_ && self.queue(runRead, 0)) {
		self.seenReads_ = reads;
	}
	// Handed over at each tick until the UI thread has gone on.
	const uint64_t deadline = self.soundDeadline_;
	if (deadline != 0 && (self.soundOver() || os_gettime_ns() >= deadline)) {
		self.soundEnded_ = true;
	}
	if (!self.watching_.load(std::memory_order_relaxed)) {
		return;
	}
	const PlayerState state = self.player_->state();
	const bool newEnd = state.ended && !(self.seenEnded_ && self.seenClip_ == state.clip);
	self.seenClip_ = state.clip;
	self.seenEnded_ = state.ended;
	if (newEnd) {
		self.endedClip_ = state.clip;
	}
}

void SequencePlayer::handleRendered(void *data) noexcept
{
	static_cast<SequencePlayer *>(data)->handOver();
}

void SequencePlayer::handOver() noexcept
{
	// Should it fail, the next tick or pass tries again.
	if (endedClip_ != 0 && queue(runEnded, endedClip_)) {
		endedClip_ = 0;
	}
	if (soundEnded_ && queue(runSoundOver, 0)) {
		soundEnded_ = false;
	}
}

void SequencePlayer::runEnded(void *param) noexcept
{
	const std::unique_ptr<Task> task(static_cast<Task *>(param));
	if (!task->alive.lock()) {
		return;
	}
	try {
		task->player->onEnded(task->clip);
	} catch (...) {
		blog(LOG_ERROR, "[tapeloop] Going on to the next source failed");
	}
}

void SequencePlayer::runRead(void *param) noexcept
{
	const std::unique_ptr<Task> task(static_cast<Task *>(param));
	if (!task->alive.lock()) {
		return;
	}
	try {
		task->player->onRead();
	} catch (...) {
		blog(LOG_ERROR, "[tapeloop] Taking what was read from disk failed");
	}
}

void SequencePlayer::runSoundOver(void *param) noexcept
{
	const std::unique_ptr<Task> task(static_cast<Task *>(param));
	if (!task->alive.lock()) {
		return;
	}
	try {
		task->player->follow();
	} catch (...) {
		blog(LOG_ERROR, "[tapeloop] Going on after the sound of a replay failed");
	}
}

} // namespace tapeloop::obs
