// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "obs/ManagerDockBackend.hpp"

#include "core/AudioRing.hpp"
#include "core/BroadcastGroups.hpp"
#include "core/FileIo.hpp"
#include "obs/ObsEncoders.hpp"
#include "obs/ProgramMuter.hpp"
#include "obs/ReplayHotkeys.hpp"
#include "obs/ReplayPlayer.hpp"
#include "obs/SourceDisplay.hpp"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <unordered_set>
#include <utility>

namespace tapeloop::obs {
namespace {

// A damaged or crafted file can name any number of sources, and the dock lists them all
// again every second. The rest still play, after the ones listed.
constexpr size_t kMaxMissingSources = 64;

// Regardless of case.
bool byName(const std::string &a, const std::string &b)
{
	return std::lexicographical_compare(a.begin(), a.end(), b.begin(), b.end(),
					    [](unsigned char x, unsigned char y) {
						    return std::tolower(x) < std::tolower(y);
					    });
}

bool addVideoInput(void *param, obs_source_t *source) noexcept
{
	if (obs_source_get_type(source) != OBS_SOURCE_TYPE_INPUT ||
	    (obs_source_get_output_flags(source) & OBS_SOURCE_VIDEO) == 0) {
		return true;
	}
	try {
		ui::DockSource entry;
		entry.uuid = obs_source_get_uuid(source);
		entry.name = obs_source_get_name(source);
		static_cast<std::vector<ui::DockSource> *>(param)->push_back(std::move(entry));
	} catch (...) {
		return false;
	}
	return true;
}

// Adds the sources of the replay that are not among the ones OBS has.
void addMissing(std::vector<ui::DockSource> &sources, std::span<const ReplaySource> replay)
{
	std::unordered_set<std::string> known;
	for (const ui::DockSource &source : sources) {
		known.insert(source.uuid);
	}
	size_t missing = 0;
	for (const ReplaySource &source : replay) {
		if (known.contains(source.key)) {
			continue;
		}
		if (missing == kMaxMissingSources) {
			break;
		}
		ui::DockSource entry;
		entry.uuid = source.key;
		entry.name = source.name;
		entry.missing = true;
		sources.push_back(std::move(entry));
		++missing;
	}
}

ui::SourceState stateOf(const SourceStatus &status)
{
	const CaptureState state = status.stats.state;
	if (state == CaptureState::Running) {
		return ui::SourceState::Running;
	}
	if (state == CaptureState::Failed) {
		return ui::SourceState::Failed;
	}
	switch (status.viewTrouble) {
	case ViewTrouble::WaitingForMemory:
		return ui::SourceState::WaitingForVideoMemory;
	case ViewTrouble::WaitingForUser:
		return ui::SourceState::NoVideoMemory;
	case ViewTrouble::TooLarge:
		return ui::SourceState::TooLarge;
	case ViewTrouble::None:
	case ViewTrouble::LowMemory:
		break;
	}
	return state == CaptureState::Waiting ? ui::SourceState::Waiting : ui::SourceState::Stopped;
}

// Where OBS's frontend puts its global audio devices: desktop audio on the first two
// channels and the microphones on the other four.
constexpr uint32_t kFirstAudioDeviceChannel = 1;
constexpr uint32_t kLastAudioDeviceChannel = 6;

bool lists(const std::vector<ui::AudioSourceChoice> &sources, const std::string &uuid)
{
	return std::any_of(sources.begin(), sources.end(),
			   [&](const ui::AudioSourceChoice &source) { return source.uuid == uuid; });
}

// Leaves out what is listed already, and a removed source, which OBS still enumerates while
// something holds it.
bool addAudioInput(void *param, obs_source_t *source) noexcept
{
	if (obs_source_get_type(source) != OBS_SOURCE_TYPE_INPUT ||
	    (obs_source_get_output_flags(source) & OBS_SOURCE_AUDIO) == 0 || obs_obj_is_private(source) ||
	    obs_source_removed(source)) {
		return true;
	}
	try {
		auto &sources = *static_cast<std::vector<ui::AudioSourceChoice> *>(param);
		ui::AudioSourceChoice entry;
		entry.uuid = obs_source_get_uuid(source);
		entry.name = obs_source_get_name(source);
		if (!lists(sources, entry.uuid)) {
			sources.push_back(std::move(entry));
		}
	} catch (...) {
		return false;
	}
	return true;
}

} // namespace

std::vector<ui::DockSource> ManagerDockBackend::sources() const
{
	std::vector<ui::DockSource> sources;
	obs_enum_sources(addVideoInput, &sources);
	for (ui::DockSource &source : sources) {
		const SourceStatus status = manager_.status(source.uuid);
		source.selected = status.selected;
		source.state = stateOf(status);
		source.buffered = status.stats.bufferedDuration;
		source.bytes = status.stats.buffer.bytes;
		source.activationLeftOut = status.activationLeftOut;
		source.encoderPath = status.stats.encoderPath;
		source.readbackReason = status.stats.readbackReason;
		source.chosenEncoder = status.stats.chosenEncoder;
		source.choiceSkipped = status.stats.choiceSkipped;
		source.hevcFailed = status.hevcFailed;
		source.budgetLimited = status.budgetLimited;
		source.lowVideoMemory = status.viewTrouble == ViewTrouble::LowMemory;
	}
	if (sequence_) {
		addMissing(sources, sequence_->replaySources());
	}
	std::sort(sources.begin(), sources.end(),
		  [](const ui::DockSource &a, const ui::DockSource &b) { return byName(a.name, b.name); });
	if (!sequence_) {
		return sources;
	}

	const ReplaySequence &order = sequence_->state().sequence();
	const std::span<const SequenceEntry> entries = order.entries();
	std::vector<std::pair<size_t, ui::DockSource>> placed;
	placed.reserve(sources.size());
	for (ui::DockSource &source : sources) {
		const size_t place = order.indexOf(source.uuid).value_or(entries.size());
		source.shown = place == entries.size() || entries[place].shown;
		placed.emplace_back(place, std::move(source));
	}
	std::stable_sort(placed.begin(), placed.end(), [](const auto &a, const auto &b) { return a.first < b.first; });
	for (size_t i = 0; i < placed.size(); ++i) {
		sources[i] = std::move(placed[i].second);
	}
	return sources;
}

ui::DockReplayAudio ManagerDockBackend::replayAudio() const
{
	const AudioRingStats held = manager_.replayAudio().stats();
	return {.buffered = held.newestTime - held.oldestTime,
		.bytes = held.bytes,
		.gaps = manager_.replayAudioHasGaps(),
		.notKept = manager_.replayAudioNotKept()};
}

uint64_t ManagerDockBackend::captureReplay()
{
	const uint64_t id = manager_.captureReplay();
	if (sequence_) {
		sequence_->cueCurrent();
	}
	return id;
}

void ManagerDockBackend::pickReplay(uint64_t id)
{
	manager_.pickReplay(id);
	if (sequence_) {
		sequence_->cueCurrent();
	}
}

bool ManagerDockBackend::setShown(const std::string &uuid, bool shown)
{
	if (!sequence_) {
		return false;
	}
	enlist(sources());
	if (!sequence_->setShown(uuid, shown)) {
		return false;
	}
	keepSequence();
	return true;
}

bool ManagerDockBackend::moveSource(const std::string &uuid, const std::string &target)
{
	if (!sequence_) {
		return false;
	}
	enlist(sources());
	// Sources the dock does not list keep their places in the sequence, and the one moved
	// lands just past the one whose place it takes, as it does in the list.
	const ReplaySequence &order = sequence_->state().sequence();
	const std::optional<size_t> moving = order.indexOf(uuid);
	const std::optional<size_t> place = order.indexOf(target);
	if (!moving || !place || !sequence_->move(*moving, *place)) {
		return false;
	}
	keepSequence();
	return true;
}

void ManagerDockBackend::keepSequence()
{
	const std::span<const SequenceEntry> entries = sequence_->state().sequence().entries();
	manager_.setSequence({entries.begin(), entries.end()});
}

void ManagerDockBackend::enlist(const std::vector<ui::DockSource> &listed)
{
	const ReplaySequence &order = sequence_->state().sequence();
	const std::span<const SequenceEntry> known = order.entries();
	std::vector<SequenceEntry> entries(known.begin(), known.end());
	for (const ui::DockSource &source : listed) {
		if (!order.indexOf(source.uuid)) {
			entries.push_back({source.uuid, true});
		}
	}
	if (entries.size() != known.size()) {
		sequence_->setEntries(std::move(entries));
	}
}

void ManagerDockBackend::setSettings(const BufferSettings &settings)
{
	manager_.setSettings(settings);
	if (sequence_) {
		sequence_->setDecodedCache(manager_.settings().decodedCacheMiB);
		sequence_->setAudioTracks(manager_.settings().replayTracks);
		sequence_->setAir(manager_.settings().air);
	}
}

DecodedCacheBounds ManagerDockBackend::decodedCacheBounds() const
{
	const ReplayPlayer *player = sequence_ ? sequence_->player() : nullptr;
	return player ? player->cacheBounds()
		      : tapeloop::decodedCacheBounds(FrameMemory::System, {0, manager_.physicalMemory()});
}

std::unique_ptr<ui::PictureSurface> ManagerDockBackend::pictureSurface()
{
	if (!sequence_ || !sequence_->source()) {
		return nullptr;
	}
	return std::make_unique<SourceDisplay>(sequence_->source());
}

ui::DockPlayer ManagerDockBackend::player() const
{
	ui::DockPlayer shown;
	const ReplayPlayer *player = sequence_ && !sequence_->closed() ? sequence_->player() : nullptr;
	if (!player) {
		return shown;
	}
	const PlayerState state = player->state();
	shown.fallback = state.fallback;
	if (!controlledPlayer(*sequence_)) {
		return shown;
	}
	shown.loaded = state.loaded;
	shown.onAir = sequence_->state().phase() == AirPhase::Source;
	shown.playing = state.playing;
	shown.rate = state.rate;
	shown.position = std::clamp(state.position, state.start, state.end) - state.start;
	shown.length = state.end - state.start;
	shown.clip = state.clip;
	return shown;
}

void ManagerDockBackend::putOnAir()
{
	if (sequence_) {
		runHotkey(HotkeyAction::PutOnAir, true, manager_, *sequence_);
	}
}

void ManagerDockBackend::putOnAirWithAudio()
{
	if (sequence_) {
		runHotkey(HotkeyAction::PutOnAirWithAudio, true, manager_, *sequence_);
	}
}

void ManagerDockBackend::takeOffAir()
{
	if (sequence_) {
		runHotkey(HotkeyAction::TakeOffAir, true, manager_, *sequence_);
	}
}

AirAudioMode ManagerDockBackend::nextAirAudio() const
{
	const AirAudioMode usual = manager_.settings().airAudioMode;
	return sequence_ ? sequence_->airAudio(usual) : usual;
}

void ManagerDockBackend::chooseNextAirAudio(AirAudioMode mode)
{
	// Closed, the sequence has forgotten the choices of the scene collection that goes, and
	// one made now would be for the next.
	if (sequence_ && !sequence_->closed()) {
		sequence_->chooseAirAudio(mode);
	}
}

void ManagerDockBackend::controlPlayer(ui::PlayerControl control, bool pressed)
{
	if (!sequence_) {
		return;
	}
	HotkeyAction action = HotkeyAction::PlayPause;
	switch (control) {
	case ui::PlayerControl::PlayPause:
		action = HotkeyAction::PlayPause;
		break;
	case ui::PlayerControl::Reverse:
		action = HotkeyAction::Reverse;
		break;
	case ui::PlayerControl::PreviousFrame:
		action = HotkeyAction::PreviousFrame;
		break;
	case ui::PlayerControl::NextFrame:
		action = HotkeyAction::NextFrame;
		break;
	case ui::PlayerControl::Slower:
		action = HotkeyAction::Slower;
		break;
	case ui::PlayerControl::Faster:
		action = HotkeyAction::Faster;
		break;
	case ui::PlayerControl::NormalSpeed:
		action = HotkeyAction::NormalSpeed;
		break;
	case ui::PlayerControl::ScrubBackward:
		runScrub(ScrubHolder::Dock, ScrubDirection::Backward, pressed, *sequence_);
		return;
	case ui::PlayerControl::ScrubForward:
		runScrub(ScrubHolder::Dock, ScrubDirection::Forward, pressed, *sequence_);
		return;
	}
	runHotkey(action, pressed, manager_, *sequence_);
}

void ManagerDockBackend::seekPlayer(Nanoseconds position, uint64_t clip)
{
	ReplayPlayer *player = sequence_ ? controlledPlayer(*sequence_) : nullptr;
	if (player) {
		player->seekFromStart(position, clip);
	}
}

void ManagerDockBackend::log(const std::string &message)
{
	blog(LOG_WARNING, "[tapeloop] %s", message.c_str());
}

std::vector<ui::DockMutedSource> ManagerDockBackend::mutedForReplay() const
{
	std::vector<ui::DockMutedSource> muted;
	const ProgramMuter *muter = sequence_ ? sequence_->muter() : nullptr;
	if (!muter) {
		return muted;
	}
	for (HeldSource &held : muter->held()) {
		muted.push_back({
			.uuid = std::move(held.original),
			.name = std::move(held.name),
			.leftMuted = held.leftMuted,
		});
	}
	// Those that show the same name keep the order of their UUIDs, so that none takes the
	// place of another in the dock from one second to the next.
	std::stable_sort(muted.begin(), muted.end(), [](const ui::DockMutedSource &a, const ui::DockMutedSource &b) {
		return byName(a.name, b.name);
	});
	return muted;
}

void ManagerDockBackend::leaveMuted(const std::string &uuid, bool leave)
{
	if (ProgramMuter *muter = sequence_ ? sequence_->muter() : nullptr) {
		muter->leaveMuted(uuid, leave);
	}
}

std::vector<ui::DockExport> ManagerDockBackend::exports() const
{
	std::vector<ui::DockExport> exports;
	for (const ExportStatus &status : manager_.exports()) {
		ui::DockExport shown;
		shown.replay = status.replay;
		shown.format = status.format;
		shown.name = status.name;
		shown.progress = status.progress;
		shown.error = status.error;
		switch (status.state) {
		case ExportStatus::State::Waiting:
			shown.state = ui::DockExport::State::Waiting;
			break;
		case ExportStatus::State::Running:
			shown.state = ui::DockExport::State::Running;
			break;
		case ExportStatus::State::Done:
			shown.state = ui::DockExport::State::Done;
			break;
		case ExportStatus::State::Failed:
			shown.state = ui::DockExport::State::Failed;
			break;
		}
		if (!status.files.empty()) {
			shown.folder = utf8FromPath(status.files.front().parent_path());
		}
		exports.push_back(std::move(shown));
	}
	return exports;
}

std::vector<ui::DockReplay> ManagerDockBackend::replays(const std::string &tag) const
{
	const std::vector<const Replay *> listed = replaysByBroadcast(manager_.library(), tag);
	std::vector<ui::DockReplay> replays;
	replays.reserve(listed.size());
	for (const Replay *found : listed) {
		ui::DockReplay replay;
		replay.id = found->id;
		replay.capturedAt = found->capturedAt;
		replay.sources = found->sources.size();
		replay.tags = found->tags;
		replay.broadcast = found->broadcast;
		replay.state = found->state;
		replay.fileName = utf8FromPath(found->manifest.stem());
		replays.push_back(std::move(replay));
	}
	return replays;
}

std::vector<std::string> ManagerDockBackend::replayTags() const
{
	const std::span<const std::string> tags = manager_.library().tags();
	return {tags.begin(), tags.end()};
}

std::vector<std::string> ManagerDockBackend::transitions() const
{
	if (!sequence_) {
		return {};
	}
	return sequence_->air().transitionNames();
}

std::vector<ui::EncoderChoice> ManagerDockBackend::encoderChoices() const
{
	std::vector<ui::EncoderChoice> choices;
	for (const EncoderInfo &encoder : replayEncoderChoices(registeredVideoEncoders())) {
		const char *name = obs_encoder_get_display_name(encoder.id.c_str());
		choices.push_back({encoder.id, name ? name : encoder.id});
	}
	return choices;
}

std::vector<ui::AudioSourceChoice> ManagerDockBackend::audioSources() const
{
	std::vector<ui::AudioSourceChoice> sources;
	for (uint32_t channel = kFirstAudioDeviceChannel; channel <= kLastAudioDeviceChannel; ++channel) {
		const OBSSourceAutoRelease device = obs_get_output_source(channel);
		if (device) {
			addAudioInput(&sources, device);
		}
	}
	const auto devices = static_cast<ptrdiff_t>(sources.size());
	obs_enum_sources(addAudioInput, &sources);
	// The order of sources().
	std::sort(sources.begin() + devices, sources.end(),
		  [](const ui::AudioSourceChoice &a, const ui::AudioSourceChoice &b) {
			  return std::lexicographical_compare(a.name.begin(), a.name.end(), b.name.begin(),
							      b.name.end(), [](unsigned char x, unsigned char y) {
								      return std::tolower(x) < std::tolower(y);
							      });
		  });
	const ReplayAudioSource &chosen = manager_.settings().replayAudio;
	if (chosen.chosen() && !lists(sources, chosen.uuid)) {
		sources.push_back({chosen.uuid, chosen.name, true});
	}
	return sources;
}

} // namespace tapeloop::obs
