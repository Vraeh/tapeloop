// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "obs/CaptureManager.hpp"

#include "core/AudioRing.hpp"
#include "core/BufferBudget.hpp"
#include "core/EncoderPolicy.hpp"
#include "core/FileIo.hpp"
#include "core/MomentCutter.hpp"
#include "core/ReplayNames.hpp"
#include "core/ReplayWriter.hpp"

#include "obs/ObsEncoders.hpp"
#include "obs/RenderAdapter.hpp"
#include "obs/SettingsData.hpp"

#include <obs.hpp>
#include <util/base.h>
#include <util/dstr.h>
#include <util/platform.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace tapeloop::obs {
namespace {

// The folder of every broadcast, inside OBS's recording folder.
constexpr std::string_view kReplayFolder = "Tapeloop";
// How many jobs the store may have, the one it is on included, before the log says the
// disk falls behind: a capture keeps its GOPs in memory until it is written, whatever
// the buffers drop.
constexpr size_t kStoreBacklogWarning = 3;
// Why a replay the store could not take is not saved. That happens when memory runs out,
// so the reason fits a string's own buffer in every standard library.
constexpr std::string_view kNotHandedOver = "not handed over";
static_assert(kNotHandedOver.size() <= 15);
// The captures waiting to be written may keep this part of the memory budget beyond the
// buffers, on top of what the buffers and the replay in the player share. A capture keeps
// the GOPs its buffer lets go of while it waits, so on a disk that falls behind they would
// grow without limit. Those never dropped are not in this part: each can keep as much as
// every buffer holds.
constexpr uint64_t kWritesShare = 4;

Nanoseconds obsTime() noexcept
{
	return Nanoseconds{static_cast<int64_t>(os_gettime_ns())};
}

bool addInput(void *param, obs_source_t *source) noexcept
{
	if (obs_source_get_type(source) != OBS_SOURCE_TYPE_INPUT) {
		return true;
	}
	try {
		const char *name = obs_source_get_name(source);
		const uint32_t flags = obs_source_get_output_flags(source);
		const bool video = (flags & OBS_SOURCE_VIDEO) != 0;
		const bool audio = (flags & OBS_SOURCE_AUDIO) != 0;
		static_cast<std::vector<SourceIdentity> *>(param)->push_back(
			{obs_source_get_uuid(source), name ? name : "", video, audio});
	} catch (...) {
		return false;
	}
	return true;
}

// libobs reads a whole UUID's length from the key it is given, whatever the key's own
// length, and gives sources UUIDs of that length only. Saved settings can hold any
// string, so a key of another length is a source not found.
OBSSourceAutoRelease sourceByUuid(const std::string &uuid)
{
	if (uuid.size() != UUID_STR_LENGTH) {
		return nullptr;
	}
	return obs_get_source_by_uuid(uuid.c_str());
}

// Follows a rename in OBS. False for a source OBS does not have, which keeps the name it had.
bool updateName(ReplayAudioSource &chosen)
{
	OBSSourceAutoRelease source = sourceByUuid(chosen.uuid);
	if (!source) {
		return false;
	}
	const char *name = obs_source_get_name(source);
	chosen.name = name ? name : "";
	return true;
}

// Finds the source again by its name once its UUID is gone, and its name as it is now.
void findAgain(ReplayAudioSource &chosen, const std::vector<SourceIdentity> &inputs)
{
	if (matchReplayAudioByName(chosen, inputs)) {
		blog(LOG_INFO, "[tapeloop] Found the replay audio source '%s' again by its name", chosen.name.c_str());
	}
	updateName(chosen);
}

// Sources that restart, unpause or refresh when they become active. Holding one active
// off air would keep it from doing so when it is cut to air, so activation leaves them
// out. The ids and settings are those of OBS 32's media source, VLC source, image
// slideshow, image source and browser source.
bool reactsToActivation(obs_source_t *source)
{
	const char *id = obs_source_get_unversioned_id(source);
	if (!id) {
		return false;
	}
	// An animated image starts over. Holding gives an image nothing else: it runs while
	// shown, which its capture already does.
	if (std::strcmp(id, "image_source") == 0) {
		return true;
	}
	OBSDataAutoRelease settings = obs_source_get_settings(source);
	if (std::strcmp(id, "ffmpeg_source") == 0) {
		// The media source never restarts a RIST input, whatever the setting says.
		const char *input = obs_data_get_bool(settings, "is_local_file")
					    ? obs_data_get_string(settings, "local_file")
					    : obs_data_get_string(settings, "input");
		return astrcmpi_n(input, "rist", 4) != 0 && obs_data_get_bool(settings, "restart_on_activate");
	}
	if (std::strcmp(id, "vlc_source") == 0 || std::strcmp(id, "slideshow") == 0) {
		// Held, one set to pause and unpause would go on playing off air and come to air
		// elsewhere than where it stopped. Both plugins read the setting without case.
		return astrcmpi(obs_data_get_string(settings, "playback_behavior"), "always_play") != 0;
	}
	if (std::strcmp(id, "browser_source") == 0) {
		return obs_data_get_bool(settings, "restart_when_active");
	}
	return false;
}

unsigned long long mib(uint64_t bytes) noexcept
{
	return (bytes >> 20) + ((bytes & 0xFFFFF) != 0 ? 1 : 0);
}

void logViewTrouble(obs_source_t *source, ViewTrouble trouble, ViewDoubt doubt, const ViewRequest &request)
{
	const char *name = obs_source_get_name(source);
	switch (trouble) {
	case ViewTrouble::LowMemory:
		blog(LOG_WARNING,
		     "[tapeloop] Video memory is short for '%s'. Its replays work, but OBS may stutter: it is not the "
		     "optimal path",
		     name);
		break;
	case ViewTrouble::WaitingForMemory:
		if (doubt == ViewDoubt::LowMemory && request.room) {
			const uint64_t extra = request.cost - std::min(request.cost, request.replaced);
			blog(LOG_WARNING,
			     "[tapeloop] '%s' needs about %llu MiB of free video memory and there are %llu MiB; trying "
			     "again on its own",
			     name, mib(extra + ViewMemoryGate::kReserve),
			     static_cast<unsigned long long>(*request.room >> 20));
		} else {
			blog(LOG_WARNING,
			     "[tapeloop] Could not get about %llu MiB of video memory for '%s'; trying again on its own",
			     mib(request.cost), name);
		}
		break;
	case ViewTrouble::WaitingForUser:
		blog(LOG_WARNING,
		     "[tapeloop] Could not get about %llu MiB of video memory for '%s' after several tries; to try "
		     "again, untick it in the dock and tick it again",
		     mib(request.cost), name);
		break;
	case ViewTrouble::None:
	case ViewTrouble::TooLarge: // Logged by the capture, with the size.
		break;
	}
}

} // namespace

CaptureManager::CaptureManager(CaptureHost &host, ReplayExporter::WriterFactory mp4, ViewConditions conditions,
			       AudioCapture::EncoderFactory audioEncoders)
	: host_(host),
	  exporter_(std::move(mp4)),
	  conditions_(std::move(conditions)),
	  physicalMemory_(os_get_sys_total_size()),
	  audio_(replayAudio_, std::move(audioEncoders)),
	  store_({}, replayAudio_, obsTime)
{
	if (!conditions_.room) {
		conditions_.room = videoMemoryRoom;
	}
	if (!conditions_.now) {
		conditions_.now = obsTime;
	}
	// It is set where nothing may throw.
	followedAudio_.reserve(UUID_STR_LENGTH);
	lifecycle_.reset(settings_.startWithOutputs, host_.streamingActive(), host_.recordingActive());
	// For as long as the manager is there and not only during a load: connecting waits while
	// another thread signals a source it created, and if that is a scene the frontend has it
	// wait for this thread.
	signal_handler_connect(obs_get_signal_handler(), "source_create", handleCreate, this);
}

CaptureManager::~CaptureManager()
{
	signal_handler_disconnect(obs_get_signal_handler(), "source_create", handleCreate, this);
	releaseAll();
}

void CaptureManager::setSettings(BufferSettings settings)
{
	settings_ = std::move(settings);
	updateName(settings_.replayAudio);
	lifecycle_.setStartWithOutputs(settings_.startWithOutputs);
	reconcile();
	saveEdit();
}

void CaptureManager::setSequence(std::vector<SequenceEntry> sequence)
{
	settings_.sequence = std::move(sequence);
	saveEdit();
}

void CaptureManager::saveEdit()
{
	if (foreignSettings_) {
		blog(LOG_WARNING, "[tapeloop] This scene collection holds settings of another version; "
				  "changes made here are not saved");
		return;
	}
	host_.requestSave();
}

bool CaptureManager::manualStart()
{
	if (!lifecycle_.manualStart()) {
		return false;
	}
	reconcile();
	return true;
}

bool CaptureManager::manualStop()
{
	if (!lifecycle_.manualStop()) {
		return false;
	}
	reconcile();
	return true;
}

void CaptureManager::onStreaming(bool active)
{
	lifecycle_.setStreaming(active);
	reconcile();
}

void CaptureManager::onRecording(bool active)
{
	lifecycle_.setRecording(active);
	reconcile();
}

void CaptureManager::onSceneCollectionCleanup()
{
	releaseAll();
	// The next start names a broadcast of the next collection.
	wasRunning_ = false;
	settings_ = BufferSettings{};
	savedNames_.clear();
	foreignSettings_ = nullptr;
	lifecycle_.reset(settings_.startWithOutputs, lifecycle_.streaming(), lifecycle_.recording());
	library_.unpick();
}

void CaptureManager::onExit()
{
	const bool again = std::exchange(exiting_, true);
	// An export running stops rather than hold OBS's exit, and the others do not start.
	exporter_.stop();
	// Before the captures stop: libobs may never stop an encoder that failed, and then OBS
	// does not close by itself, and ending it would lose what is still to be written.
	try {
		finishWrites();
	} catch (...) {
		// The captures hold sources, which must go whatever happens here.
		blog(LOG_ERROR, "[tapeloop] Waiting for the replays being written failed as OBS exits");
	}
	releaseAll();
	takeExportResults();
	if (again) {
		return;
	}
	for (const auto &[ticket, export_] : exports_) {
		if (export_.state == ExportStatus::State::Waiting) {
			blog(LOG_WARNING, "[tapeloop] The export of '%s' was not started, OBS is closing",
			     export_.name.c_str());
		}
	}
}

void CaptureManager::poll()
{
	// With the graphics context entered no capture starts, and stopping one can deadlock
	// with the graphics thread; the next poll does what this one would have.
	if (exiting_ || gs_get_context()) {
		return;
	}
	// Before the results are taken, so a capture dropped shows at once.
	boundWrites();
	takeStoreResults();
	takeExportResults();
	library_.releaseExpired();

	for (auto it = entries_.begin(); it != entries_.end();) {
		if (it->second->removed) {
			stop(it->first, *it->second);
			it = entries_.erase(it);
		} else {
			++it;
		}
	}

	const Nanoseconds now = obsTime();
	for (const auto &[uuid, entry] : entries_) {
		const CaptureStats stats = entry->capture.stats();
		noteHevcFailure(uuid, *entry, stats);
		noteMissingKeyframes(uuid, *entry, stats, now);
		if (stats.state != CaptureState::Running || entry->capture.bufferOutOfWindow(now)) {
			entry->capture.expireBuffer(now);
		}
		entry->capture.settleByteNeed(now);
	}
	evictReplayAudio(now);

	followOutputs();
	followReplayAudio();
	if (!lifecycle_.running()) {
		return;
	}

	std::optional<std::vector<EncoderInfo>> candidates;
	roundRoom_.reset();
	for (const std::string &uuid : settings_.selectedSources()) {
		auto found = entries_.find(uuid);
		const bool fresh = found == entries_.end();
		if (fresh) {
			found = entries_.emplace(uuid, std::make_unique<Entry>()).first;
		}
		Entry &entry = *found->second;
		StartOutcome outcome = StartOutcome::Started;
		if (fresh) {
			outcome = start(uuid, entry, false, true, candidates);
		} else if (!entry.capture.active()) {
			if (entry.retry) {
				outcome = start(uuid, entry, entry.retryKeepsBuffer, true, candidates);
			}
		} else if (!entry.capture.sourceSizeMatches()) {
			// The view keeps the size it started with, so the capture restarts on the
			// source's new size; the buffer sees the restart as a discontinuity.
			blog(LOG_INFO, "[tapeloop] A captured source changed size, restarting its capture");
			stop(uuid, entry);
			// A view left with an encoder that never stopped gives nothing back.
			const bool viewLeft = entry.capture.stats().state == CaptureState::Failed;
			entry.replacedCost = viewLeft ? 0 : entry.viewCost;
			outcome = start(uuid, entry, true, false, candidates);
			entry.replacedCost = 0;
		} else {
			// What leaves a source out of activation can change while it is captured.
			updateActivation(uuid, entry, entry.source);
			recheckLowMemory(entry);
		}
		// A failed entry stays, so that only what poll is meant to retry is tried again.
		if (outcome == StartOutcome::SourceRemoved) {
			entries_.erase(found);
		}
	}
	applyBudget();
}

void CaptureManager::save(obs_data_t *collection) const
{
	if (foreignSettings_) {
		obs_data_set_obj(collection, kSettingsKey, foreignSettings_);
		return;
	}
	SavedSettings saved = saveSettings(settings_);
	// Unlike the sources below, this one is kept when the collection does not have it.
	ReplayAudioSource audio = settings_.replayAudio;
	updateName(audio);
	saved.replayAudioSourceName = std::move(audio.name);
	// Settings of a source the collection no longer has would only pile up.
	std::vector<SavedSource> kept;
	for (SavedSource &source : saved.sources) {
		OBSSourceAutoRelease found = sourceByUuid(source.uuid);
		if (found) {
			source.name = obs_source_get_name(found);
			kept.push_back(std::move(source));
		}
	}
	saved.sources = std::move(kept);
	std::vector<SavedSequenceEntry> listed;
	for (SavedSequenceEntry &entry : saved.sequence) {
		OBSSourceAutoRelease found = sourceByUuid(entry.uuid);
		if (found) {
			entry.name = obs_source_get_name(found);
			listed.push_back(std::move(entry));
		}
	}
	saved.sequence = std::move(listed);
	OBSDataAutoRelease data = createSettingsData(saved);
	obs_data_set_obj(collection, kSettingsKey, data);
}

void CaptureManager::load(obs_data_t *collection)
{
	foreignSettings_ = nullptr;
	savedNames_.clear();
	BufferSettings settings;
	std::map<std::string, std::string> listedNames;
	OBSDataAutoRelease data = obs_data_get_obj(collection, kSettingsKey);
	if (data) {
		const SavedSettings saved = readSettingsData(data);
		if (std::optional<BufferSettings> loaded = loadSettings(saved)) {
			settings = std::move(*loaded);
			for (const SavedSource &source : saved.sources) {
				savedNames_[source.uuid] = source.name;
			}
			for (const SavedSequenceEntry &entry : saved.sequence) {
				listedNames.emplace(entry.uuid, entry.name);
			}
		} else {
			blog(LOG_WARNING,
			     "[tapeloop] This scene collection has settings of version %lld, which this version "
			     "does not know; they are kept as they are and the defaults apply",
			     static_cast<long long>(saved.version));
			foreignSettings_ = std::move(data);
		}
	}

	std::vector<SourceIdentity> inputs;
	obs_enum_sources(addInput, &inputs);
	findAgain(settings.replayAudio, inputs);
	for (const auto &move : matchSourcesByName(settings, savedNames_, inputs)) {
		blog(LOG_INFO, "[tapeloop] Found the saved source '%s' again by its name",
		     savedNames_.at(move.first).c_str());
	}
	matchSequenceByName(settings.sequence, listedNames, inputs);

	settings_ = std::move(settings);
	lifecycle_.reset(settings_.startWithOutputs, host_.streamingActive(), host_.recordingActive());
	for (const std::string &uuid : settings_.selectedSources()) {
		OBSSourceAutoRelease source = sourceByUuid(uuid);
		if (!source) {
			const auto name = savedNames_.find(uuid);
			blog(LOG_INFO, "[tapeloop] The selected source '%s' is not in this scene collection",
			     name != savedNames_.end() && !name->second.empty() ? name->second.c_str() : uuid.c_str());
		}
	}
	reconcile();
}

void CaptureManager::preload(obs_data_t *collection)
{
	loadingAudio_.reset();
	if (!kReplayAudioSupported || exiting_) {
		return;
	}
	ReplayAudioSource chosen = readReplayAudio(collection);
	if (chosen.chosen()) {
		loadingAudio_ = std::move(chosen);
	}
}

SourceStatus CaptureManager::status(const std::string &uuid) const
{
	SourceStatus status;
	const auto source = settings_.sources.find(uuid);
	status.selected = source != settings_.sources.end() && source->second.selected;
	const auto found = entries_.find(uuid);
	if (found != entries_.end()) {
		status.stats = found->second->capture.stats();
		status.activationLeftOut = found->second->activationLeftOut;
		status.budgetLimited = found->second->budgetLimited;
		status.viewTrouble = found->second->viewTrouble;
	}
	status.hevcFailed = failedHevc_.contains(uuid);
	return status;
}

const SourceBuffer *CaptureManager::buffer(const std::string &uuid) const
{
	const auto found = entries_.find(uuid);
	return found != entries_.end() ? found->second->capture.buffer() : nullptr;
}

uint64_t CaptureManager::captureReplay()
{
	std::vector<MomentSource> sources;
	for (const auto &[uuid, entry] : entries_) {
		if (const SourceBuffer *held = entry->capture.buffer()) {
			sources.push_back({uuid, *held});
		}
	}
	// Packets carry the time of the frames they encode, on the clock OBS stamps video with.
	const Nanoseconds now = obsTime();
	// Each source gives the window of its own buffer, the length the buffer started with,
	// so the moment reaches back as far as the longest of those that hold anything.
	Nanoseconds reach{0};
	for (const MomentSource &source : sources) {
		if (source.buffer.get().stats().gopCount != 0) {
			reach = std::max(reach, source.buffer.get().window());
		}
	}
	// Whatever source is chosen by now, or none: what the ring holds was kept with this video.
	MomentCut cut = cutMoment(sources, now, reach, &replayAudio_);
	if (cut.moment.clips.empty()) {
		return 0;
	}
	// OBS may have had no recording folder when the buffers started.
	if (broadcastFolder_.empty()) {
		placeBroadcast();
	}
	const auto capturedAt = std::chrono::system_clock::now();
	ReplayCapture capture;
	capture.id = newReplayId();
	capture.folder = broadcastFolder_;
	capture.stem = replayFileStem(localTimeOf(capturedAt));
	capture.capturedAtUtc =
		std::chrono::duration_cast<std::chrono::nanoseconds>(capturedAt.time_since_epoch()).count();
	capture.capturedAtClock = now;
	capture.start = cut.moment.start;
	capture.end = cut.moment.end;
	for (MomentClip &clip : cut.moment.clips) {
		OBSSourceAutoRelease source = sourceByUuid(clip.sourceKey);
		const char *name = source ? obs_source_get_name(source) : nullptr;
		capture.sources.push_back({std::move(clip.sourceKey), name ? name : "", std::move(clip.clip)});
	}
	const uint64_t id = library_.addCaptured(capture, broadcastName_);
	if (id == 0) {
		return 0;
	}
	blog(LOG_INFO, "[tapeloop] Captured replay %llu from %zu sources, %zu of them with nothing in range",
	     static_cast<unsigned long long>(id), sources.size(), cut.skipped.size());
	if (capture.folder.empty()) {
		blog(LOG_WARNING, "[tapeloop] Replay %llu is not saved: OBS has no recording folder",
		     static_cast<unsigned long long>(id));
		library_.notSaved(id, "OBS has no recording folder");
		return id;
	}
	try {
		// The entry for the ticket is made first, since nothing may fail once the store has
		// the capture: the replay would be marked not saved while it is written. Tickets
		// start at 1.
		auto entry = writing_.extract(writing_.try_emplace(0, id).first);
		entry.key() = store_.write(std::move(capture), library_.find(id)->files);
		writing_.insert(std::move(entry));
	} catch (...) {
		blog(LOG_WARNING, "[tapeloop] Replay %llu could not be saved: it could not be handed to the writer",
		     static_cast<unsigned long long>(id));
		library_.notSaved(id, std::string(kNotHandedOver));
		throw;
	}
	const size_t backlog = store_.pending();
	// A disk that has nothing to do while a replay waits for its sound is not behind.
	if (backlog < kStoreBacklogWarning || store_.awaitsAudio()) {
		backlogLogged_ = false;
	} else if (!backlogLogged_) {
		blog(LOG_WARNING,
		     "[tapeloop] The disk falls behind: the writer has %zu replays, tag edits or scans to do, "
		     "and every replay among them keeps its footage in memory",
		     backlog);
		backlogLogged_ = true;
	}
	boundWrites();
	return id;
}

void CaptureManager::loadLibrary()
{
	const std::filesystem::path base = replayFolder();
	if (!base.empty()) {
		store_.scan(base);
	}
	scannedFolder_ = base;
}

void CaptureManager::finishWrites()
{
	// Taking in a capture can ask for its tags to be written.
	do {
		store_.waitUntilIdle();
		takeStoreResults();
	} while (store_.pending() != 0);
}

bool CaptureManager::tagReplay(uint64_t id, std::string_view tag)
{
	if (!library_.addTag(id, tag)) {
		return false;
	}
	saveTags(id);
	return true;
}

bool CaptureManager::untagReplay(uint64_t id, std::string_view tag)
{
	if (!library_.removeTag(id, tag)) {
		return false;
	}
	saveTags(id);
	return true;
}

bool CaptureManager::deleteReplayTag(std::string_view tag)
{
	const std::vector<uint64_t> holding = library_.heldBy(tag);
	if (!library_.deleteTag(tag)) {
		return false;
	}
	for (const uint64_t id : holding) {
		saveTags(id);
	}
	return true;
}

std::filesystem::path CaptureManager::replayFolder() const
{
	const std::string recording = host_.recordingFolder();
	if (recording.empty()) {
		return {};
	}
	return pathFromUtf8(recording) / pathFromUtf8(kReplayFolder);
}

void CaptureManager::nameBroadcast()
{
	broadcastName_ =
		broadcastFolderName(host_.sceneCollectionName(), localTimeOf(std::chrono::system_clock::now()));
	placeBroadcast();
}

void CaptureManager::placeBroadcast()
{
	const std::filesystem::path base = replayFolder();
	broadcastFolder_ = base.empty() ? std::filesystem::path() : base / pathFromUtf8(broadcastName_);
	if (base.empty()) {
		return;
	}
	blog(LOG_INFO, "[tapeloop] Replays of these buffers go to '%s'", utf8FromPath(broadcastFolder_).c_str());
	// A recording folder set or changed since OBS loaded has replays of its own.
	if (base != scannedFolder_) {
		loadLibrary();
	}
}

bool CaptureManager::exportReplay(uint64_t id, ExportFormat format)
{
	const Replay *replay = library_.find(id);
	if (exiting_ || !replay || replay->state != ReplayState::Stored || !exporter_.canExport(format)) {
		return false;
	}
	ExportStatus status;
	status.replay = id;
	status.format = format;
	status.name = utf8FromPath(replay->manifest.stem());
	ExportRequest request;
	request.format = format;
	request.manifest = replay->manifest;
	request.index = replay->index;
	request.live = replay->live;
	request.tags = tagsToWrite(*replay);
	blog(LOG_INFO, "[tapeloop] Exporting '%s' %s", status.name.c_str(),
	     format == ExportFormat::Mp4 ? "to MP4" : "as a replay file");
	const uint64_t ticket = exporter_.exportReplay(std::move(request));
	exports_.emplace(ticket, std::move(status));
	return true;
}

std::vector<ExportStatus> CaptureManager::exports() const
{
	const std::optional<ExportProgress> progress = exporter_.progress();
	std::vector<ExportStatus> statuses;
	for (const auto &[ticket, export_] : exports_) {
		statuses.push_back(export_);
		if (progress && progress->ticket == ticket) {
			statuses.back().state = ExportStatus::State::Running;
			statuses.back().progress = progress->packets == 0
							   ? 0.0
							   : static_cast<double>(progress->packetsDone) /
								     static_cast<double>(progress->packets);
		}
	}
	return statuses;
}

void CaptureManager::finishExports()
{
	exporter_.waitUntilIdle();
	takeExportResults();
}

void CaptureManager::takeExportResults()
{
	for (ExportResult &result : exporter_.poll()) {
		const auto found = exports_.find(result.ticket);
		if (found == exports_.end()) {
			continue;
		}
		ExportStatus &status = found->second;
		if (result.error.empty()) {
			status.state = ExportStatus::State::Done;
			status.files = std::move(result.files);
			const std::string folder =
				status.files.empty() ? std::string{} : utf8FromPath(status.files.front().parent_path());
			if (status.files.size() == 1) {
				blog(LOG_INFO, "[tapeloop] Exported '%s' to 1 file in '%s'", status.name.c_str(),
				     folder.c_str());
			} else {
				blog(LOG_INFO, "[tapeloop] Exported '%s' to %zu files in '%s'", status.name.c_str(),
				     status.files.size(), folder.c_str());
			}
		} else {
			status.state = ExportStatus::State::Failed;
			status.error = std::move(result.error);
			blog(LOG_WARNING, "[tapeloop] The export of '%s' failed: %s", status.name.c_str(),
			     status.error.c_str());
		}
	}
	// What the dock shows is the last few.
	constexpr size_t kKeptExports = 64;
	while (exports_.size() > kKeptExports && (exports_.begin()->second.state == ExportStatus::State::Done ||
						  exports_.begin()->second.state == ExportStatus::State::Failed)) {
		exports_.erase(exports_.begin());
	}
}

void CaptureManager::takeStoreResults()
{
	for (StoreResult &result : store_.poll()) {
		switch (result.kind) {
		case StoreResult::Kind::Capture: {
			const auto found = writing_.find(result.ticket);
			if (found == writing_.end()) {
				break;
			}
			const uint64_t id = found->second;
			writing_.erase(found);
			if (!result.written) {
				blog(LOG_WARNING, "[tapeloop] Replay %llu could not be saved: %s",
				     static_cast<unsigned long long>(id), result.error.c_str());
				library_.notSaved(id, result.error);
				break;
			}
			blog(LOG_INFO,
			     "[tapeloop] Replay %llu saved as '%s': %llu bytes written, %zu GOPs new, %zu on disk already",
			     static_cast<unsigned long long>(id), utf8FromPath(result.written->manifest).c_str(),
			     static_cast<unsigned long long>(result.written->bytesAppended),
			     result.written->gopsAppended, result.written->gopsShared);
			if (!result.written->warning.empty()) {
				blog(LOG_WARNING,
				     "[tapeloop] Replay %llu was saved, but it may not survive a power loss: %s",
				     static_cast<unsigned long long>(id), result.written->warning.c_str());
			}
			// Tags given while it was being written were not in the capture.
			const bool tagged = !library_.tagsOf(id).empty();
			library_.stored(id, result.written->manifest, std::move(result.written->index));
			if (tagged) {
				saveTags(id);
			}
			break;
		}
		case StoreResult::Kind::Tags:
			if (!result.error.empty()) {
				blog(LOG_WARNING, "[tapeloop] The tags of '%s' could not be saved: %s",
				     utf8FromPath(result.manifest).c_str(), result.error.c_str());
			}
			break;
		case StoreResult::Kind::Scan:
			if (!result.scan) {
				blog(LOG_WARNING, "[tapeloop] The replays on disk could not be read: %s",
				     result.error.c_str());
				break;
			}
			for (const std::filesystem::path &removed : result.scan->removed) {
				blog(LOG_INFO, "[tapeloop] Deleted '%s', which a crash left half written",
				     utf8FromPath(removed).c_str());
			}
			for (const std::string &error : result.scan->errors) {
				blog(LOG_WARNING, "[tapeloop] Reading the replays on disk: %s", error.c_str());
			}
			LeftOutTags leftOut;
			for (const FoundReplay &found : result.scan->replays) {
				if (!found.intact) {
					blog(LOG_WARNING, "[tapeloop] The replay '%s' is damaged",
					     utf8FromPath(found.manifest).c_str());
				}
				library_.addFound(found, leftOut);
			}
			blog(LOG_INFO, "[tapeloop] Found %zu replays on disk", result.scan->replays.size());
			if (const size_t left = leftOut.pastReplayLimit + leftOut.pastLibraryLimit + leftOut.tooLong;
			    left != 0) {
				blog(LOG_WARNING,
				     "[tapeloop] Left %zu tags of replays on disk out of the tag list, %zu for being "
				     "past %zu on a replay, %zu for being past %zu in all and %zu for being longer than "
				     "%zu characters; their files keep them",
				     left, leftOut.pastReplayLimit, kMaxTagsPerReplay, leftOut.pastLibraryLimit,
				     kMaxTags, leftOut.tooLong, kMaxTagLength);
			}
			break;
		}
	}
	if (!priorityLogged_) {
		if (const std::optional<bool> low = store_.lowPriority()) {
			priorityLogged_ = true;
			if (!*low) {
				blog(LOG_WARNING,
				     "[tapeloop] Replays are written at normal I/O priority: the system refused a "
				     "lower one");
			}
		}
	}
}

void CaptureManager::saveTags(uint64_t id)
{
	const Replay *replay = library_.find(id);
	if (replay && replay->state == ReplayState::Stored && !replay->manifest.empty()) {
		store_.writeTags(replay->manifest, tagsToWrite(*replay));
	}
}

void CaptureManager::reconcile()
{
	if (exiting_) {
		return;
	}
	const bool stopped = wasRunning_ && !lifecycle_.running();
	if (lifecycle_.running() && !wasRunning_) {
		nameBroadcast();
		for (auto &[uuid, entry] : entries_) {
			entry->viewHistory.buffersStarted();
		}
	}
	wasRunning_ = lifecycle_.running();
	followReplayAudio();

	for (auto it = entries_.begin(); it != entries_.end();) {
		const auto source = settings_.sources.find(it->first);
		if (source == settings_.sources.end() || !source->second.selected) {
			stop(it->first, *it->second);
			it = entries_.erase(it);
		} else {
			++it;
		}
	}

	if (!lifecycle_.running()) {
		for (auto &[uuid, entry] : entries_) {
			stop(uuid, *entry);
			// The next start keeps neither the replays nor the place of this one.
			entry->retry = false;
			entry->retryKeepsBuffer = false;
			entry->viewTrouble = ViewTrouble::None;
			entry->loggedTrouble = ViewTrouble::None;
			entry->viewCost = 0;
		}
		applyBudget();
		if (stopped) {
			host_.buffersStopped();
		}
		return;
	}
	std::optional<std::vector<EncoderInfo>> candidates;
	roundRoom_.reset();
	for (const std::string &uuid : settings_.selectedSources()) {
		auto found = entries_.find(uuid);
		if (found == entries_.end()) {
			found = entries_.emplace(uuid, std::make_unique<Entry>()).first;
		}
		Entry &entry = *found->second;
		if (entry.capture.active()) {
			updateActivation(uuid, entry, entry.source);
			continue;
		}
		// A restart that waits still has the replays from before it.
		const bool keepBuffer = entry.retry && entry.retryKeepsBuffer;
		if (start(uuid, entry, keepBuffer, false, candidates) == StartOutcome::SourceRemoved) {
			entries_.erase(found);
		}
	}
	applyBudget();
}

void CaptureManager::applyBudget()
{
	std::vector<Entry *> running;
	std::vector<size_t> needs;
	for (auto &[uuid, entry] : entries_) {
		entry->budgetLimited = false;
		if (const size_t need = entry->capture.byteNeed(); need != 0) {
			running.push_back(entry.get());
			needs.push_back(need);
		}
	}
	const std::vector<size_t> shares = shareBudget(needs, budgetBesideAudio(memoryBudget(), replayAudioByteNeed()));
	for (size_t i = 0; i < running.size(); ++i) {
		running[i]->capture.limitBytes(shares[i]);
		// The margin of a need is for a bitrate that runs over; a share without it still
		// holds the length.
		running[i]->budgetLimited = shares[i] < nominalReplayBytes(needs[i]);
	}
}

size_t CaptureManager::replayAudioByteNeed() const
{
	if (!kReplayAudioSupported || !settings_.replayAudio.chosen()) {
		return 0;
	}
	Nanoseconds longest{0};
	for (const std::string &uuid : settings_.selectedSources()) {
		// A buffer that runs keeps the length it started with.
		const auto found = entries_.find(uuid);
		const bool runs = found != entries_.end() && found->second->capture.byteNeed() != 0;
		longest =
			std::max(longest, runs ? found->second->capture.buffer()->window() : settings_.lengthFor(uuid));
	}
	return audioByteNeed(replayAudioBitrateKbps(mixFormat().channels), longest);
}

void CaptureManager::evictReplayAudio(Nanoseconds now)
{
	// The replays that wait for their last sound take all of it from the ring again.
	std::optional<Nanoseconds> oldest = store_.settleAudio();
	for (const auto &[uuid, entry] : entries_) {
		if (const SourceBuffer *held = entry->capture.buffer()) {
			oldest = earliestStart(std::array{oldest, held->oldestStart()});
		}
	}
	replayAudio_.evict(oldest, now);
}

std::vector<KeyedBuffer> CaptureManager::keyedBuffers() const
{
	std::vector<KeyedBuffer> buffers;
	buffers.reserve(entries_.size());
	for (const auto &[uuid, entry] : entries_) {
		buffers.push_back({uuid, entry->capture.buffer()});
	}
	return buffers;
}

void CaptureManager::boundWrites() noexcept
{
	try {
		// Of the whole budget, or cueing a replay would lower the bound and drop captures.
		const uint64_t budget = bufferBudget(settings_.bufferMemoryMiB, physicalMemory_);
		const auto bound = static_cast<size_t>(
			std::min<uint64_t>(budget / kWritesShare, std::numeric_limits<size_t>::max()));
		std::vector<uint64_t> playing;
		if (const uint64_t id = host_.replayPlaying(); id != 0) {
			for (const auto &[ticket, replay] : writing_) {
				if (replay == id) {
					playing.push_back(ticket);
				}
			}
		}
		if (store_.dropWaiting(bound, keyedBuffers(), nullptr, playing) != 0) {
			writesDropped_ = true;
		}
		// NOLINTNEXTLINE(bugprone-empty-catch): the next poll looks again.
	} catch (...) {
	}
}

CaptureSettings CaptureManager::captureSettings(const std::string &uuid,
						std::optional<std::vector<EncoderInfo>> &candidates) const
{
	if (!candidates) {
		candidates = replayEncoderCandidates(registeredVideoEncoders(), renderVendor(),
						     settings_.encoderPreferences());
	}
	CaptureSettings settings;
	settings.encoderPreferences = settings_.encoderPreferences();
	settings.resolution = settings_.resolutionFor(uuid);
	settings.bufferLength = settings_.lengthFor(uuid);
	settings.candidates = *candidates;
	if (const auto failed = failedHevc_.find(uuid); failed != failedHevc_.end()) {
		const std::vector<EncoderInfo> encoders = registeredVideoEncoders();
		for (const std::string &id : failed->second) {
			settings.candidates = candidatesAfterHevcFailure(settings.candidates, encoders, id);
		}
		// A choice whose HEVC failed gives way to its H.264, which the dock says already.
		if (std::find(failed->second.begin(), failed->second.end(), settings.encoderPreferences.chosen) !=
		    failed->second.end()) {
			settings.encoderPreferences.chosen.clear();
		}
	}
	return settings;
}

Vendor CaptureManager::renderVendor() const
{
	if (!renderVendor_) {
		renderVendor_ = renderAdapterVendor();
	}
	return *renderVendor_;
}

uint64_t CaptureManager::memoryNeeded() const
{
	uint64_t needed = nominalReplayBytes(replayAudioByteNeed());
	std::optional<std::vector<EncoderInfo>> candidates;
	for (const std::string &uuid : settings_.selectedSources()) {
		const auto found = entries_.find(uuid);
		size_t need = found != entries_.end() ? found->second->capture.byteNeed() : 0;
		if (need == 0) {
			OBSSourceAutoRelease source = sourceByUuid(uuid);
			if (source) {
				need = SourceCapture::estimateByteNeed(source, captureSettings(uuid, candidates));
			}
		}
		const uint64_t nominal = nominalReplayBytes(need);
		needed = nominal > std::numeric_limits<uint64_t>::max() - needed ? std::numeric_limits<uint64_t>::max()
										 : needed + nominal;
	}
	return needed;
}

uint64_t CaptureManager::memoryBudget() const
{
	return budgetBesidePlayback(bufferBudget(settings_.bufferMemoryMiB, physicalMemory_), playbackBytes_);
}

void CaptureManager::setPlaybackBytes(uint64_t bytes)
{
	if (bytes == playbackBytes_) {
		return;
	}
	playbackBytes_ = bytes;
	applyBudget();
}

CaptureManager::StartOutcome CaptureManager::start(const std::string &uuid, Entry &entry, bool keepBuffer, bool quiet,
						   std::optional<std::vector<EncoderInfo>> &candidates)
{
	entry.retry = false;
	entry.retryKeepsBuffer = keepBuffer;
	OBSSourceAutoRelease source = sourceByUuid(uuid);
	// A removed source can still be found while something holds it.
	if (source && obs_source_removed(source)) {
		return StartOutcome::SourceRemoved;
	}
	if (!source) {
		entry.retry = true;
		return StartOutcome::Failed;
	}
	if (entry.viewTrouble == ViewTrouble::WaitingForUser) {
		return StartOutcome::Failed;
	}
	FrameSize size{obs_source_get_width(source), obs_source_get_height(source)};
	const bool sized = size.width > 0 && size.height > 0;
	// Nothing here shows it meanwhile, and some sources have no size then. Showing one to
	// look would find it too large again, every other poll.
	if (entry.viewTrouble == ViewTrouble::TooLarge && (!sized || SourceCapture::tooLarge(size))) {
		entry.retry = true;
		return StartOutcome::Failed;
	}
	// Before the size: a media source that plays only while active has no size until it
	// is.
	updateActivation(uuid, entry, source);
	size = {obs_source_get_width(source), obs_source_get_height(source)};
	if (quiet && (size.width == 0 || size.height == 0)) {
		entry.capture.hold(source);
		entry.viewTrouble = ViewTrouble::None;
		entry.retry = true;
		return StartOutcome::Failed;
	}
	if (quiet && entry.viewTrouble == ViewTrouble::WaitingForMemory && size == entry.triedSize &&
	    conditions_.now() < entry.lookAt) {
		entry.retry = true;
		return StartOutcome::Failed;
	}

	ViewAttempt attempt;
	CaptureSettings settings = captureSettings(uuid, candidates);
	settings.admitView = [&](const ViewPlan &plan) {
		return admitView(entry, plan, attempt);
	};
	const StartResult result = entry.capture.start(source, settings, keepBuffer);
	settleView(entry, source, attempt, result);
	if (result != StartResult::Started) {
		entry.retry = entry.retry || result == StartResult::NoSourceSize ||
			      result == StartResult::InsideGraphics;
		if (!entry.retry || entry.viewTrouble == ViewTrouble::TooLarge) {
			entry.activation.reset();
		}
		return StartOutcome::Failed;
	}

	entry.removed = false;
	signal_handler_connect(obs_source_get_signal_handler(source), "remove", handleRemove, &entry.removed);
	entry.source = std::move(source);
	return StartOutcome::Started;
}

bool CaptureManager::admitView(Entry &entry, const ViewPlan &plan, ViewAttempt &attempt)
{
	attempt.asked = true;
	attempt.size = plan.source;
	attempt.request = {.cost = viewMemoryCost(plan.source, plan.output, plan.encoderTextures),
			   .replaced = entry.replacedCost,
			   .ran = entry.viewCost,
			   .room = roomLeft(),
			   .now = conditions_.now()};
	attempt.answer = viewGate_.ask(entry.viewHistory, attempt.request);
	if (attempt.answer.start == ViewStart::Rehearse && !rehearseView(plan)) {
		viewGate_.failed(entry.viewHistory, attempt.request, ViewFailure::Rehearsal);
		attempt.answer = viewGate_.ask(entry.viewHistory, attempt.request);
	}
	return attempt.answer.start != ViewStart::Wait;
}

void CaptureManager::settleView(Entry &entry, obs_source_t *source, const ViewAttempt &attempt, StartResult result)
{
	if (result == StartResult::InsideGraphics) {
		return;
	}
	const ViewRequest &request = attempt.request;
	ViewAnswer answer = attempt.answer;
	ViewTrouble trouble = ViewTrouble::None;
	if (result == StartResult::SourceTooLarge) {
		trouble = ViewTrouble::TooLarge;
	} else if (attempt.asked && (result == StartResult::ViewRefused || result == StartResult::ViewFailed)) {
		if (result == StartResult::ViewFailed) {
			viewGate_.failed(entry.viewHistory, request,
					 answer.start == ViewStart::Rehearse ? ViewFailure::RehearsedView
									     : ViewFailure::PlainView);
			answer = viewGate_.ask(entry.viewHistory, request);
		}
		trouble = answer.until ? ViewTrouble::WaitingForMemory : ViewTrouble::WaitingForUser;
		entry.triedSize = attempt.size;
		entry.lookAt = answer.until.value_or(Nanoseconds{0});
	} else if (attempt.asked && result != StartResult::Error) {
		entry.viewHistory.viewStarted();
	}

	if (result == StartResult::Started) {
		entry.viewCost = request.cost;
		if (std::optional<uint64_t> &room = roomLeft()) {
			// Whole, even when it replaces another: the report may count that one as gone.
			*room -= std::min(*room, request.cost);
		}
		// A view no larger than the one it replaces is let in whatever the room, which
		// may or may not show yet what the old one gave back.
		const bool stillLow = entry.viewTrouble == ViewTrouble::LowMemory && request.room &&
				      *request.room < request.cost + ViewMemoryGate::kReserve;
		if (answer.doubt == ViewDoubt::LowMemory || stillLow) {
			trouble = ViewTrouble::LowMemory;
			entry.lookAt = request.now + ViewMemoryGate::kRecheck;
		}
	} else if (trouble == ViewTrouble::TooLarge) {
		entry.retry = true;
	} else if (trouble == ViewTrouble::WaitingForMemory) {
		// Shown, so that a source that only has its size while shown can change it.
		entry.capture.hold(source);
		entry.retry = true;
	} else if (trouble == ViewTrouble::WaitingForUser) {
		entry.capture.stop();
	}

	if (trouble != entry.loggedTrouble) {
		logViewTrouble(source, trouble, answer.doubt, request);
	}
	entry.viewTrouble = trouble;
	entry.loggedTrouble = trouble;
}

void CaptureManager::recheckLowMemory(Entry &entry)
{
	if (entry.viewTrouble != ViewTrouble::LowMemory) {
		return;
	}
	const Nanoseconds now = conditions_.now();
	if (now < entry.lookAt) {
		return;
	}
	entry.lookAt = now + ViewMemoryGate::kRecheck;
	const std::optional<uint64_t> &room = roomLeft();
	if (room && *room >= ViewMemoryGate::kReserve) {
		entry.viewTrouble = ViewTrouble::None;
		entry.loggedTrouble = ViewTrouble::None;
	}
}

std::optional<uint64_t> &CaptureManager::roomLeft()
{
	if (!roundRoom_) {
		roundRoom_ = conditions_.room();
	}
	return *roundRoom_;
}

void CaptureManager::noteHevcFailure(const std::string &uuid, const Entry &entry, const CaptureStats &stats)
{
	if (stats.state != CaptureState::Failed || !stats.encoderFailed) {
		return;
	}
	const char *codec = obs_get_encoder_codec(stats.encoderId.c_str());
	if (!codec || std::strcmp(codec, "hevc") != 0) {
		return;
	}
	std::vector<std::string> &failed = failedHevc_[uuid];
	if (std::find(failed.begin(), failed.end(), stats.encoderId) != failed.end()) {
		return;
	}
	failed.push_back(stats.encoderId);
	const char *name = entry.source ? obs_source_get_name(entry.source) : nullptr;
	blog(LOG_WARNING, "[tapeloop] %s failed while capturing '%s', which tries H.264 first from its next start",
	     stats.encoderId.c_str(), name ? name : uuid.c_str());
}

void CaptureManager::noteMissingKeyframes(const std::string &uuid, Entry &entry, const CaptureStats &stats,
					  Nanoseconds now)
{
	const std::optional<uint64_t> unsaid = entry.missingKeyframes.read(stats.buffer.droppedOpenGops, now);
	if (!unsaid) {
		return;
	}
	const char *name = entry.source ? obs_source_get_name(entry.source) : nullptr;
	const char *shown = name ? name : uuid.c_str();
	const auto seconds =
		static_cast<long long>(std::chrono::duration_cast<std::chrono::seconds>(kMaxOpenGop).count());
	if (*unsaid == 0) {
		blog(LOG_WARNING,
		     "[tapeloop] The encoder of '%s' sent no keyframe for %lld s, so nothing of this source can be "
		     "kept until one arrives",
		     shown, seconds);
	} else {
		blog(LOG_WARNING,
		     "[tapeloop] The encoder of '%s' sent no keyframe for %lld s, so nothing of this source can be "
		     "kept until one arrives, as happened %llu more times since this was last said",
		     shown, seconds, static_cast<unsigned long long>(*unsaid));
	}
}

void CaptureManager::stop(const std::string &uuid, Entry &entry)
{
	// A failure is noted before the capture forgets its encoder, whenever it stops.
	noteHevcFailure(uuid, entry, entry.capture.stats());
	if (entry.source) {
		signal_handler_disconnect(obs_source_get_signal_handler(entry.source), "remove", handleRemove,
					  &entry.removed);
		entry.source = nullptr;
	}
	entry.capture.stop();
	entry.activation.reset();
	entry.activationLeftOut = false;
}

void CaptureManager::updateActivation(const std::string &uuid, Entry &entry, obs_source_t *source)
{
	if (!source) {
		return;
	}
	const bool wanted = settings_.activateFor(uuid);
	entry.activationLeftOut = wanted && reactsToActivation(source);
	if (wanted && !entry.activationLeftOut) {
		entry.activation.hold(source);
	} else {
		entry.activation.reset();
	}
}

void CaptureManager::Activation::hold(obs_source_t *source)
{
	if (source_) {
		return;
	}
	source_ = obs_source_get_ref(source);
	if (source_) {
		obs_source_inc_active(source_);
	}
}

void CaptureManager::Activation::reset() noexcept
{
	if (source_) {
		obs_source_dec_active(source_);
		obs_source_release(source_);
		source_ = nullptr;
	}
}

void CaptureManager::releaseAll()
{
	stopReplayAudio();
	for (auto &[uuid, entry] : entries_) {
		stop(uuid, *entry);
	}
	entries_.clear();
	// Once the audio thread is gone, which had audio to add until then.
	store_.endAudioWaits();
	replayAudio_.clear();
	audioLastLost_.reset();
}

void CaptureManager::followOutputs()
{
	const bool streaming = host_.streamingActive();
	if (streaming != lifecycle_.streaming()) {
		onStreaming(streaming);
	}
	const bool recording = host_.recordingActive();
	if (recording != lifecycle_.recording()) {
		onRecording(recording);
	}
}

void CaptureManager::followReplayAudio()
{
	loadingAudio_.reset();
	// Once the source is gone its name can no longer be asked for. A global audio device
	// switched off and on again comes back with that name and another UUID. It is looked for
	// each time and not only by the poll, because followCreated() may have it captured by
	// now, and what is not found here is captured no longer.
	if (!updateName(settings_.replayAudio) && settings_.replayAudio.chosen()) {
		std::vector<SourceIdentity> inputs;
		obs_enum_sources(addInput, &inputs);
		findAgain(settings_.replayAudio, inputs);
	}
	if (!kReplayAudioSupported || !settings_.replayAudio.chosen()) {
		stopReplayAudio();
		return;
	}
	const std::string &chosen = settings_.replayAudio.uuid;
	OBSSourceAutoRelease source = sourceByUuid(chosen);
	expectAudioOf(chosen);
	audio_.setBuffersRunning(lifecycle_.running());
	audio_.follow(source);
	const Nanoseconds offset = source ? Nanoseconds(obs_source_get_sync_offset(source)) : audioOffset_;
	// What was lost since the last look can be from before the source or its offset changed.
	noteLostAudio(audio_.counts(), std::max(offset, audioOffset_));
	audioOffset_ = offset;
	if (!lifecycle_.running()) {
		awaitedAudio_.reset();
	} else if (!awaitedAudio_ || awaitedAudio_->uuid != chosen) {
		// Once the callback is off the source before, so that none of its packets is later.
		awaitedAudio_ = AwaitedAudio{chosen, conditions_.now(), std::nullopt, Nanoseconds{0}};
	}
}

void CaptureManager::expectAudioOf(std::string_view uuid) noexcept
{
	if (followedAudio_ == uuid) {
		return;
	}
	// A replay does not end with the sound of a source followed after it was taken.
	store_.endAudioWaits();
	followedAudio_ = uuid;
}

void CaptureManager::stopReplayAudio() noexcept
{
	loadingAudio_.reset();
	noteLostAudio(audio_.stop(), audioOffset_);
	audioCounts_ = {};
	awaitedAudio_.reset();
}

void CaptureManager::noteLostAudio(const AudioCounts &counts, Nanoseconds offset) noexcept
{
	const AudioCounts before = std::exchange(audioCounts_, counts);
	// What is dropped while the buffers are stopped was not to be kept.
	const bool dropped = awaitedAudio_ && counts.dropped > before.dropped;
	if (dropped || counts.leftOut > before.leftOut) {
		const Nanoseconds now = conditions_.now();
		audioLastLost_ = saturatingAdd(now, offset);
		if (awaitedAudio_) {
			awaitedAudio_->lostSince = awaitedAudio_->lostSince.value_or(now);
			awaitedAudio_->lostUntil = now;
		}
	}
	if (awaitedAudio_ && counts.kept > before.kept) {
		awaitedAudio_->lostSince.reset();
	}
}

void CaptureManager::followCreated(obs_source_t *source) noexcept
{
	if (!kReplayAudioSupported || exiting_) {
		return;
	}
	const ReplayAudioSource &chosen = loadingAudio_ ? *loadingAudio_ : settings_.replayAudio;
	if (!chosen.chosen()) {
		return;
	}
	if (chosen.uuid != obs_source_get_uuid(source)) {
		// In a duplicated collection every source has another UUID. One with the right UUID
		// can still come after this. While OBS has that one, a source with the name is
		// another: the chosen one was renamed since the last poll.
		const char *name = obs_source_get_name(source);
		const bool hasAudio = (obs_source_get_output_flags(source) & OBS_SOURCE_AUDIO) != 0;
		const OBSSourceAutoRelease byUuid = sourceByUuid(chosen.uuid);
		if (!hasAudio || !name || chosen.name != name || byUuid) {
			return;
		}
	}
	expectAudioOf(obs_source_get_uuid(source));
	audio_.follow(source);
}

void CaptureManager::handleCreate(void *data, calldata_t *params) noexcept
{
	// Other plugins create sources on threads of their own, where nothing else here may be
	// touched: the load or the poll finds those. The frontend creates its own on this one.
	auto &manager = *static_cast<CaptureManager *>(data);
	if (std::this_thread::get_id() != manager.uiThread_) {
		return;
	}
	if (auto *source = static_cast<obs_source_t *>(calldata_ptr(params, "source"))) {
		manager.followCreated(source);
	}
}

bool CaptureManager::noReplayAudioReceived() const
{
	if (!awaitedAudio_) {
		return false;
	}
	const std::optional<AudioIntakeStats> stats = audio_.stats();
	return noAudioReceived(conditions_.now(), awaitedAudio_->since, stats ? stats->lastArrival : std::nullopt);
}

bool CaptureManager::replayAudioNotKept() const
{
	// Up to the last loss and not up to now: none comes while the source is paused.
	return awaitedAudio_ && awaitedAudio_->lostSince &&
	       saturatingSub(awaitedAudio_->lostUntil, *awaitedAudio_->lostSince) >= kNoAudioAfter;
}

bool CaptureManager::replayAudioHasGaps() const
{
	const AudioRingStats held = replayAudio_.stats();
	return audioLastLost_ && held.packetCount != 0 && *audioLastLost_ >= held.oldestTime;
}

void CaptureManager::handleRemove(void *data, calldata_t *) noexcept
{
	// The signal can come inside libobs's own source enumeration on the UI thread, where
	// stopping a capture would hold its locks, so poll does the stopping.
	*static_cast<std::atomic<bool> *>(data) = true;
}

} // namespace tapeloop::obs
