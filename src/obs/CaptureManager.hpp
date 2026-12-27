// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

#include "core/BufferLifecycle.hpp"
#include "core/BufferSettings.hpp"
#include "core/FailurePacer.hpp"
#include "core/ReplayExport.hpp"
#include "core/ReplayLibrary.hpp"
#include "core/ReplayStore.hpp"
#include "core/ViewMemory.hpp"
#include "obs/SourceCapture.hpp"

#include <obs.hpp>

#include <atomic>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace tapeloop::obs {

// Implemented with obs-frontend-api; tests replace it.
class CaptureHost {
public:
	CaptureHost() = default;
	virtual ~CaptureHost() = default;

	CaptureHost(const CaptureHost &) = delete;
	CaptureHost &operator=(const CaptureHost &) = delete;
	CaptureHost(CaptureHost &&) = delete;
	CaptureHost &operator=(CaptureHost &&) = delete;

	virtual bool streamingActive() const = 0;
	virtual bool recordingActive() const = 0;
	// Asks for a save now rather than at OBS's next one, so that a crash after an
	// edit loses nothing.
	virtual void requestSave() = 0;
	// In UTF-8; empty when OBS has none.
	virtual std::string recordingFolder() const = 0;
	virtual std::string sceneCollectionName() const = 0;
	// Not called for a scene collection cleanup or OBS's exit, which the host hears
	// of from the frontend.
	virtual void buffersStopped() = 0;
	// The replay on air, cued or fading out, whose footage may be only in memory
	// while it is not written yet; zero when there is none. It must also name a
	// replay whose Put on air is under way, or a poll meanwhile could drop its write.
	virtual uint64_t replayPlaying() const = 0;
};

enum class ViewTrouble {
	None,
	// It runs, but OBS may stutter for lack of video memory.
	LowMemory,
	// Tried again on its own.
	WaitingForMemory,
	// Its view failed too often; tried again only when the buffers start or it is
	// selected again.
	WaitingForUser,
	// Tried again once the source is smaller.
	TooLarge,
};

// Tests replace it.
struct ViewConditions {
	// Empty when nothing reports it.
	std::function<std::optional<uint64_t>()> room;
	std::function<Nanoseconds()> now;
};

struct SourceStatus {
	bool selected = false;
	CaptureStats stats;
	// The settings ask to keep it active off air, but it restarts when it becomes
	// active, so it is not held.
	bool activationLeftOut = false;
	// From its next start until OBS closes it tries the same vendor's H.264 first.
	bool hevcFailed = false;
	// It holds less than its length, for the memory budget.
	bool budgetLimited = false;
	ViewTrouble viewTrouble = ViewTrouble::None;
};

struct ExportStatus {
	enum class State { Waiting, Running, Done, Failed };

	uint64_t replay = 0;
	ExportFormat format = ExportFormat::Mp4;
	State state = State::Waiting;
	// The replay's manifest, without its extension.
	std::string name;
	// From 0 to 1.
	double progress = 0.0;
	std::vector<std::filesystem::path> files;
	std::string error;
};

// UI thread only.
class CaptureManager {
public:
	// Without an MP4 writer, replays export only as replay files. What conditions
	// leaves out is asked of the computer.
	explicit CaptureManager(CaptureHost &host, ReplayExporter::WriterFactory mp4 = {},
				ViewConditions conditions = {});
	~CaptureManager();

	CaptureManager(const CaptureManager &) = delete;
	CaptureManager &operator=(const CaptureManager &) = delete;
	CaptureManager(CaptureManager &&) = delete;
	CaptureManager &operator=(CaptureManager &&) = delete;

	const BufferSettings &settings() const noexcept { return settings_; }
	// Saved unless the collection holds settings of another version, kept as they
	// came. The selection, activation off air and the memory budget reach running
	// captures at once; any other change reaches a capture at its next start.
	void setSettings(BufferSettings settings);
	// Saved as setSettings() saves.
	void setSequence(std::vector<SequenceEntry> sequence);

	bool running() const noexcept { return lifecycle_.running(); }
	bool manualControlEnabled() const noexcept { return lifecycle_.manualControlEnabled(); }
	bool manualStart();
	bool manualStop();

	void onStreaming(bool active);
	void onRecording(bool active);
	// Keeps no source reference, so that the frontend can free them all. The replays
	// stay, but none stays picked: the pick was made for the collection that goes.
	void onSceneCollectionCleanup();
	// A collection renamed or duplicated opens again too, but without
	// onSceneCollectionChanging().
	void onSceneCollectionChanging() noexcept { collectionChanging_ = true; }
	void onSceneCollectionChanged() noexcept
	{
		if (std::exchange(collectionChanging_, false)) {
			++collectionsOpened_;
		}
	}
	// Does not rise while a collection is still loading.
	uint64_t collectionsOpened() const noexcept { return collectionsOpened_; }
	// Finishes the replays being written, and nothing starts again. Called again, it
	// only finishes writing the tags edited meanwhile.
	void onExit();

	// Meant to run every second or so.
	void poll();

	// Under kSettingsKey of the scene collection's data. Saving leaves out sources
	// the collection no longer has. Loading finds a source whose UUID changed, as
	// every UUID does in a duplicated collection, by its saved name (see
	// matchSourcesByName).
	void save(obs_data_t *collection) const;
	void load(obs_data_t *collection);

	SourceStatus status(const std::string &uuid) const;
	// Null when the source has no buffer.
	const SourceBuffer *buffer(const std::string &uuid) const;

	// Keeps all that every buffer holds, a stopped one's included, as one replay,
	// written in the background. Zero when no buffer holds anything.
	uint64_t captureReplay();
	// In the background. Again when buffers start with OBS recording somewhere else.
	void loadLibrary();
	// Blocks until the store has nothing left to do.
	void finishWrites();
	// Whether captures waiting to be written were dropped since OBS started, as they
	// kept more than a quarter of the whole memory budget beyond the buffers. The one
	// being written, the newest and the one of the replay that plays are neither
	// dropped nor counted, so together they can keep far more than that while a write
	// stalls.
	bool writesDropped() const noexcept { return writesDropped_; }
	const ReplayLibrary &library() const noexcept { return library_; }
	ReplayStore &store() noexcept { return store_; }
	// For every buffer together, less what playback may hold.
	uint64_t memoryBudget() const;
	// What playing a replay may hold besides the buffers.
	void setPlaybackBytes(uint64_t bytes);
	uint64_t playbackBytes() const noexcept { return playbackBytes_; }
	// For the selected sources' lengths at their target bitrates, running or not,
	// without the margin each buffer has for a bitrate that runs over.
	uint64_t memoryNeeded() const;
	uint64_t physicalMemory() const noexcept { return physicalMemory_; }
	// Also written into the manifest of a stored replay.
	bool tagReplay(uint64_t id, std::string_view tag);
	bool untagReplay(uint64_t id, std::string_view tag);
	bool deleteReplayTag(std::string_view tag);
	bool pickReplay(uint64_t id) { return library_.pick(id); }
	// In the background, into the Export folder of the replay's broadcast folder.
	// False for a replay that is not stored, a format not available here, or once OBS
	// is closing.
	bool exportReplay(uint64_t id, ExportFormat format);
	bool canExport(ExportFormat format) const noexcept { return exporter_.canExport(format); }
	// Oldest first; only the last ones finished are kept.
	std::vector<ExportStatus> exports() const;
	// Blocks until they are done.
	void finishExports();
	// Empty while OBS has no recording folder; then the first capture after it has
	// one names it.
	const std::filesystem::path &broadcastFolder() const noexcept { return broadcastFolder_; }
	// Where every broadcast folder is.
	std::filesystem::path replayFolder() const;

private:
	// Keeps a source active, as if it were on air, until reset or destroyed. This
	// does not put it in the program audio: libobs mixes in only the sources on a
	// canvas that mixes audio, and a capture's view does not.
	class Activation {
	public:
		Activation() = default;
		~Activation() { reset(); }

		Activation(const Activation &) = delete;
		Activation &operator=(const Activation &) = delete;
		Activation(Activation &&) = delete;
		Activation &operator=(Activation &&) = delete;

		void hold(obs_source_t *source);
		void reset() noexcept;

	private:
		obs_source_t *source_ = nullptr;
	};

	struct Entry {
		SourceCapture capture;
		// Held while capturing, with the remove signal connected to removed.
		OBSSourceAutoRelease source;
		// Set on whatever thread removes the source.
		std::atomic<bool> removed{false};
		// Starting failed for a reason that may pass, so poll tries again with
		// the same keepBuffer.
		bool retry = false;
		bool retryKeepsBuffer = false;
		// Held while the capture runs or waits.
		Activation activation;
		bool activationLeftOut = false;
		bool budgetLimited = false;
		// For the GOPs the buffer dropped for want of a keyframe.
		CountedFailurePacer missingKeyframes;
		ViewHistory viewHistory;
		ViewTrouble viewTrouble = ViewTrouble::None;
		// The last one logged. A source that loses its size for a moment keeps
		// it.
		ViewTrouble loggedTrouble = ViewTrouble::None;
		// While it waits for video memory: the size it was tried at, and when
		// poll tries it again unless that changes.
		FrameSize triedSize;
		// With LowMemory, when poll looks at the room again.
		Nanoseconds lookAt{0};
		// Of the last view that ran; zero when none has since the buffers
		// started.
		uint64_t viewCost = 0;
		// The same, while the restart that replaces that view runs.
		uint64_t replacedCost = 0;
	};

	struct ViewAttempt {
		bool asked = false;
		FrameSize size;
		ViewRequest request;
		ViewAnswer answer;
	};

	enum class StartOutcome { Started, Failed, SourceRemoved };

	void reconcile();
	void applyBudget();
	// For the store to tell what a capture keeps beyond its buffer.
	std::vector<KeyedBuffer> keyedBuffers() const;
	// Drops captures as writesDropped() says. Without the memory to look at them it
	// leaves them to the next poll, so that neither a capture nor a poll fails for
	// it.
	void boundWrites() noexcept;
	// candidates is filled on first use, so a batch of starts reads the encoders and
	// the render adapter once. A quiet start does not try a source without a size: it
	// only shows it on the capture's view, without logging.
	StartOutcome start(const std::string &uuid, Entry &entry, bool keepBuffer, bool quiet,
			   std::optional<std::vector<EncoderInfo>> &candidates);
	// Runs the rehearsal the gate asks for, if any.
	bool admitView(Entry &entry, const ViewPlan &plan, ViewAttempt &attempt);
	void settleView(Entry &entry, obs_source_t *source, const ViewAttempt &attempt, StartResult result);
	void recheckLowMemory(Entry &entry);
	// Asked at most once in a round of starts, less what the views started since then
	// take.
	std::optional<uint64_t> &roomLeft();
	// candidates is filled as for start.
	CaptureSettings captureSettings(const std::string &uuid,
					std::optional<std::vector<EncoderInfo>> &candidates) const;
	// Asked once: it stays until OBS restarts, and asking enters the graphics
	// context, which the dock would do every second.
	Vendor renderVendor() const;
	void stop(const std::string &uuid, Entry &entry);
	void updateActivation(const std::string &uuid, Entry &entry, obs_source_t *source);
	void releaseAll();
	void followOutputs();
	void noteHevcFailure(const std::string &uuid, const Entry &entry, const CaptureStats &stats);
	static void noteMissingKeyframes(const std::string &uuid, Entry &entry, const CaptureStats &stats,
					 Nanoseconds now);
	void nameBroadcast();
	// Leaves the folder empty while OBS has no recording folder.
	void placeBroadcast();
	void takeStoreResults();
	void takeExportResults();
	// Only for a replay stored on disk.
	void saveTags(uint64_t id);
	static void handleRemove(void *data, calldata_t *) noexcept;
	void saveEdit();

	CaptureHost &host_;
	ReplayExporter exporter_;
	ViewConditions conditions_;
	ViewMemoryGate viewGate_;
	// Null until a start or a recheck of this round asks.
	std::optional<std::optional<uint64_t>> roundRoom_;
	// By ticket, so in the order they were asked for.
	std::map<uint64_t, ExportStatus> exports_;
	BufferSettings settings_;
	bool collectionChanging_ = false;
	uint64_t collectionsOpened_ = 0;
	uint64_t physicalMemory_ = 0;
	uint64_t playbackBytes_ = 0;
	mutable std::optional<Vendor> renderVendor_;
	BufferLifecycle lifecycle_;
	ReplayLibrary library_;
	std::map<std::string, std::unique_ptr<Entry>> entries_;
	// To find a source whose UUID changed, and for log lines about sources that are
	// not found.
	std::map<std::string, std::string> savedNames_;
	// Of a version this build does not know, written back as they came.
	OBSDataAutoRelease foreignSettings_;
	bool exiting_ = false;
	// At the last reconcile, to name a broadcast when the buffers start.
	bool wasRunning_ = false;
	std::string broadcastName_;
	std::filesystem::path broadcastFolder_;
	// Where the library was last read from.
	std::filesystem::path scannedFolder_;
	// The replay of each capture the store is writing, by ticket.
	std::map<uint64_t, uint64_t> writing_;
	// By source, in the order they failed.
	std::map<std::string, std::vector<std::string>> failedHevc_;
	bool priorityLogged_ = false;
	// Until a capture finds the store caught up.
	bool backlogLogged_ = false;
	bool writesDropped_ = false;
	ReplayStore store_;
};

} // namespace tapeloop::obs
