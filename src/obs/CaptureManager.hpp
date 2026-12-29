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
#include <chrono>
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

// What the manager asks the OBS frontend. The plugin implements it with
// obs-frontend-api; tests replace it.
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
	// The settings were edited: have them saved at once, so that a crash right after an
	// edit loses nothing.
	virtual void requestSave() = 0;
	// The folder OBS records into, in UTF-8; empty when it has none.
	virtual std::string recordingFolder() const = 0;
	virtual std::string sceneCollectionName() const = 0;
	// The buffers stopped, as the outputs ended or the user stopped them. Not for a scene
	// collection cleanup or OBS's exit, which the host hears of from the frontend.
	virtual void buffersStopped() = 0;
	// The library's replay on air, cued or fading out, whose footage may be only in memory
	// while it is not written yet; zero when there is none. It must also name a replay
	// whose Put on air is under way, or a poll meanwhile could drop its write.
	virtual uint64_t replayPlaying() const = 0;
};

// What a source's view is short of, whether its capture runs or not.
enum class ViewTrouble {
	None,
	// It runs, but with so little video memory left that OBS may stutter.
	LowMemory,
	// It is not captured for lack of video memory, and is tried again on its own.
	WaitingForMemory,
	// Its view failed too often to go on trying: only a start of the buffers does, or
	// selecting it again.
	WaitingForUser,
	// It is larger than any view, and is tried again once it is not.
	TooLarge,
};

// What the manager asks the computer before it starts a view. Tests replace it.
struct ViewConditions {
	// The video memory OBS can still take; empty when nothing reports it.
	std::function<std::optional<uint64_t>()> room;
	std::function<Nanoseconds()> now;
};

struct SourceStatus {
	bool selected = false;
	CaptureStats stats;
	// The settings ask to keep it active off air, but it restarts when it becomes active,
	// so it is not held.
	bool activationLeftOut = false;
	// Its HEVC encoder failed while it ran, so from its next start until OBS closes it
	// tries the same vendor's H.264 first.
	bool hevcFailed = false;
	// It failed, poll does not start it again, and libobs still holds an encoder that a
	// capture of it had to leave.
	bool encoderLeft = false;
	// The buffers together need more memory than the budget, so this one holds less than
	// its length.
	bool budgetLimited = false;
	ViewTrouble viewTrouble = ViewTrouble::None;
};

// An export asked for since OBS started.
struct ExportStatus {
	enum class State { Waiting, Running, Done, Failed };

	uint64_t replay = 0;
	ExportFormat format = ExportFormat::Mp4;
	State state = State::Waiting;
	// The name of the replay's manifest without its extension.
	std::string name;
	// From 0 to 1 while it runs.
	double progress = 0.0;
	// What it wrote, once done.
	std::vector<std::filesystem::path> files;
	std::string error;
};

// Every selected source with its capture and buffer, started and stopped as the buffer
// lifecycle and the settings say. Every call runs on the UI thread.
class CaptureManager {
public:
	// Without an MP4 writer, replays export only as replay files. What conditions leaves
	// out is asked of the computer.
	explicit CaptureManager(CaptureHost &host, ReplayExporter::WriterFactory mp4 = {},
				ViewConditions conditions = {});
	~CaptureManager();

	CaptureManager(const CaptureManager &) = delete;
	CaptureManager &operator=(const CaptureManager &) = delete;
	CaptureManager(CaptureManager &&) = delete;
	CaptureManager &operator=(CaptureManager &&) = delete;

	const BufferSettings &settings() const noexcept { return settings_; }
	// An edit of the settings, which the host is asked to save unless the collection
	// holds settings of another version, kept as they came. Sources selected while the
	// buffers run start at once and unselected ones stop and free their buffer, and
	// activation off air reaches running captures at once; any other change reaches a
	// capture at its next start.
	void setSettings(BufferSettings settings);
	// An edit of the dock's list alone, saved as setSettings() saves.
	void setSequence(std::vector<SequenceEntry> sequence);

	bool running() const noexcept { return lifecycle_.running(); }
	bool manualControlEnabled() const noexcept { return lifecycle_.manualControlEnabled(); }
	// False when refused.
	bool manualStart();
	bool manualStop();

	void onStreaming(bool active);
	void onRecording(bool active);
	// The scene collection is being cleared: every capture stops, every buffer goes and
	// no source reference is kept, so that the frontend can free them all. The replays
	// stay, but none stays picked: the pick was made for the collection that goes.
	void onSceneCollectionCleanup();
	// The frontend goes to another scene collection, and once it finished opening it, whose
	// settings are in place by then. A collection renamed or duplicated opens again too,
	// but nothing said that it would change.
	void onSceneCollectionChanging() noexcept { collectionChanging_ = true; }
	void onSceneCollectionChanged() noexcept
	{
		if (std::exchange(collectionChanging_, false)) {
			++collectionsOpened_;
		}
	}
	// How many times it went to one. It does not rise while one is still loading.
	uint64_t collectionsOpened() const noexcept { return collectionsOpened_; }
	// OBS is closing: the exports stop, the replays being written are finished, the captures
	// stop, and nothing starts again. The settings stay as they are. Called again, it only
	// finishes writing the tags edited meanwhile.
	void onExit();

	// Stops the captures of removed sources, restarts captures whose encoder failed or whose
	// source changed size keeping their buffers, retries selected sources that had no size,
	// were not found, were too large or wait for video memory, catches up with output changes
	// the frontend did not report, takes in what the store did, and lets the library forget
	// the frames of replays the buffers no longer hold. Meant to run every second or so.
	void poll();

	// How many times poll() restarts the capture of a source whose encoder fails, until the
	// buffers stop or the source is unselected, and how long after one restart the next can
	// come. libobs may never free a hardware encoder that failed, and a graphics card takes
	// only so many, so a capture that ran well in between gets no more of them.
	static constexpr int kMaxRestarts = 3;
	static constexpr std::chrono::milliseconds kRestartWait = std::chrono::seconds(10);
	// Changes the wait between restarts in every manager, for tests.
	static void setRestartWait(std::chrono::milliseconds wait) noexcept { restartWait_ = wait; }

	// The settings under kSettingsKey of the scene collection's data. Saving leaves out
	// sources the collection no longer has. Loading finds a source whose UUID changed,
	// as every UUID does in a duplicated collection, by its saved name (see
	// matchSourcesByName), and starts the lifecycle over with the collection's own
	// settings. The dock's list keeps only sources the collection has, found the same
	// way.
	void save(obs_data_t *collection) const;
	void load(obs_data_t *collection);

	SourceStatus status(const std::string &uuid) const;
	// Null when the source has no buffer.
	const SourceBuffer *buffer(const std::string &uuid) const;

	// Keeps what every captured buffer holds as one replay: the range reaches back from
	// now to the oldest frame any buffer holds, and each source's clip is all its buffer
	// holds, a stopped buffer's included. Buffers keep recording. The replay is written in
	// the background into the broadcast folder named when the buffers last started, and
	// the library keeps only its index. Zero when no buffer holds anything.
	uint64_t captureReplay();
	// Reads back, in the background, the replays of every broadcast folder. Called once
	// OBS has loaded, and again when buffers start with OBS recording somewhere else.
	void loadLibrary();
	// Waits for the replays being written and takes in what became of them.
	void finishWrites();
	// Whether the disk fell so far behind since OBS started that captures waiting to be
	// written were dropped, some of the older ones, as they kept more than a quarter of the
	// whole memory budget beyond the buffers. The one being written, the newest and the one
	// of the replay that plays are neither dropped nor counted, so together they can keep
	// far more than that while a write stalls.
	bool writesDropped() const noexcept { return writesDropped_; }
	const ReplayLibrary &library() const noexcept { return library_; }
	// Reads the library's replays for whoever plays them.
	ReplayStore &store() noexcept { return store_; }
	// The memory every buffer may hold together, from the settings and the computer's
	// memory, which is zero when it cannot be read, less what playback may hold.
	uint64_t memoryBudget() const;
	// What playing a replay may hold besides the buffers, which share what it leaves of the
	// budget, never less than half.
	void setPlaybackBytes(uint64_t bytes);
	uint64_t playbackBytes() const noexcept { return playbackBytes_; }
	// What the selected sources need for their lengths at their target bitrates, without
	// the margin each buffer has for a bitrate that runs over: the need of each buffer
	// running, and for the others what a start now would give.
	uint64_t memoryNeeded() const;
	uint64_t physicalMemory() const noexcept { return physicalMemory_; }
	// Each changes the library, and writes the tags of a replay stored on disk into its
	// manifest.
	bool tagReplay(uint64_t id, std::string_view tag);
	bool untagReplay(uint64_t id, std::string_view tag);
	bool deleteReplayTag(std::string_view tag);
	bool pickReplay(uint64_t id) { return library_.pick(id); }
	// Exports a stored replay into the Export folder of its broadcast folder, in the
	// background. False for a replay that is not stored, a format not available here, or
	// once OBS is closing.
	bool exportReplay(uint64_t id, ExportFormat format);
	bool canExport(ExportFormat format) const noexcept { return exporter_.canExport(format); }
	// The exports asked for since OBS started, oldest first; only the last ones finished
	// are kept.
	std::vector<ExportStatus> exports() const;
	// Waits for the exports asked for and takes in what became of them.
	void finishExports();
	// Where the replays of the buffers that run now go: a folder named after the scene
	// collection and the minute they started, under OBS's recording folder. Empty while
	// OBS has no recording folder; then the first capture after it has one names it.
	const std::filesystem::path &broadcastFolder() const noexcept { return broadcastFolder_; }
	// Where every broadcast folder is.
	std::filesystem::path replayFolder() const;

private:
	// Keeps a source active, as if it were on air, until reset or destroyed. Activation
	// adds the source to no view of the program: libobs mixes into the program audio
	// only the sources on a canvas that mixes audio, and a capture's view does not.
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

	// What became of an encoder that failed, since the buffers started or the source was
	// selected.
	struct Recovery {
		// It failed, or none started for the source's new size, and the capture has not
		// started since.
		bool failed = false;
		// The start that failed was for a new size, so the next one takes a length set
		// since.
		bool resized = false;
		int restarts = 0;
		// When the last restart was over.
		Nanoseconds lastRestart{0};
		// An encoder that got its frames through memory never stopped, and the capture has
		// not started since. It ends the restarts: another could hold OBS up as long again.
		bool encoderLeft = false;
		// The log says that no restart is left.
		bool gaveUp = false;

		bool over() const noexcept { return encoderLeft || restarts >= kMaxRestarts; }
	};

	struct Entry {
		SourceCapture capture;
		// Held while capturing, with the remove signal connected to removed.
		OBSSourceAutoRelease source;
		// Set by the remove signal, from whatever thread removes the source.
		std::atomic<bool> removed{false};
		// Starting failed for lack of a size, of video memory or of the source itself, or
		// came from inside the graphics, which poll retries with the same keepBuffer.
		bool retry = false;
		bool retryKeepsBuffer = false;
		// Held while the capture runs or waits, when the settings ask for it and the source
		// does not restart when it becomes active.
		Activation activation;
		bool activationLeftOut = false;
		bool budgetLimited = false;
		Recovery recovery;
		// Of the GOPs the buffer dropped for want of a keyframe.
		CountedFailurePacer missingKeyframes;
		ViewHistory viewHistory;
		ViewTrouble viewTrouble = ViewTrouble::None;
		// The last one logged, which a source that loses its size for a moment keeps.
		ViewTrouble loggedTrouble = ViewTrouble::None;
		// While it waits for video memory: the size it was tried at, and when poll tries it
		// again unless that changes.
		FrameSize triedSize;
		// With LowMemory, when poll looks at the room again.
		Nanoseconds lookAt{0};
		// What the last view that ran takes; zero when none has since the buffers started.
		uint64_t viewCost = 0;
		// The same, while the restart that replaces that view runs.
		uint64_t replacedCost = 0;
	};

	// What was asked and answered about the view of one start, and whether it was.
	struct ViewAttempt {
		bool asked = false;
		FrameSize size;
		ViewRequest request;
		ViewAnswer answer;
	};

	// By the UUID of the source.
	using Entries = std::map<std::string, std::unique_ptr<Entry>>;

	// What a start found out about the source.
	enum class StartOutcome { Started, Failed, SourceRemoved };

	void reconcile();
	// Shares the memory budget among the buffers that run, by what each needs.
	void applyBudget();
	// Each source's buffer, for the store to tell what a capture keeps beyond it.
	std::vector<KeyedBuffer> keyedBuffers() const;
	// Drops captures waiting to be written that keep too much beyond the buffers, as
	// writesDropped() says. Without the memory to look at them it leaves them to the next
	// poll, so that neither a capture nor a poll fails for it.
	void boundWrites() noexcept;
	// candidates is filled on first use, so a batch of starts reads the encoders and the
	// render adapter once. A quiet start does not try a source without a size: it only
	// shows it on the capture's view, without logging.
	StartOutcome start(const std::string &uuid, Entry &entry, bool keepBuffer, bool quiet,
			   std::optional<std::vector<EncoderInfo>> &candidates);
	// Takes in an encoder that failed, and says so once when no restart is left for it.
	static void noteFailure(const std::string &uuid, Entry &entry, const CaptureStats &stats);
	// Whether poll may still restart a capture that failed.
	static bool restartsLeft(const Entry &entry) noexcept;
	static bool restartDue(const Entry &entry, Nanoseconds now) noexcept;
	// Whether poll restarts the capture now, which the log then says with the reason.
	static bool takeRestart(const std::string &uuid, Entry &entry, Nanoseconds now);
	// Whether the view may be created now, after a rehearsal when the gate asks for one.
	bool admitView(Entry &entry, const ViewPlan &plan, ViewAttempt &attempt);
	// Takes in how the start went, and has poll retry one that waits for video memory or a
	// smaller source.
	void settleView(Entry &entry, obs_source_t *source, const ViewAttempt &attempt, StartResult result);
	// Whether the memory is still short for a source running with LowMemory.
	void recheckLowMemory(Entry &entry);
	// The room there is, asked at most once in a round of starts, less what the views
	// started since then take.
	std::optional<uint64_t> &roomLeft();
	// What a start of the source is given, candidates filled as for start.
	CaptureSettings captureSettings(const std::string &uuid,
					std::optional<std::vector<EncoderInfo>> &candidates) const;
	// The vendor of the adapter OBS renders on, asked once: it stays until OBS restarts,
	// and asking enters the graphics context, which the dock would do every second.
	Vendor renderVendor() const;
	// Stops the captures it applies to, and gives their entries. They share one wait, so
	// OBS is held up once however many encoders never stop.
	std::vector<Entries::iterator>
	stopIf(const std::function<bool(const std::string &uuid, Entry &entry)> &applies);
	// Holds the source active or lets go of it, as the settings and the source's own
	// restart setting now say.
	void updateActivation(const std::string &uuid, Entry &entry, obs_source_t *source);
	void releaseAll();
	void followOutputs();
	void noteHevcFailure(const std::string &uuid, const Entry &entry, const CaptureStats &stats);
	static void noteMissingKeyframes(const std::string &uuid, Entry &entry, const CaptureStats &stats,
					 Nanoseconds now);
	void nameBroadcast();
	// The folder of the broadcast named when the buffers started, once OBS has a
	// recording folder.
	void placeBroadcast();
	void takeStoreResults();
	void takeExportResults();
	// Has the store write the replay's tags when it is stored on disk.
	void saveTags(uint64_t id);
	static void handleRemove(void *data, calldata_t *) noexcept;
	void saveEdit();

	static inline std::chrono::milliseconds restartWait_ = kRestartWait;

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
	Entries entries_;
	// Names saved with the settings, to find a source whose UUID changed and for log
	// lines about sources that are not found.
	std::map<std::string, std::string> savedNames_;
	// Settings of a version this build does not know, written back as they came.
	OBSDataAutoRelease foreignSettings_;
	bool exiting_ = false;
	// Whether the buffers ran at the last reconcile, to name a broadcast when they start.
	bool wasRunning_ = false;
	std::string broadcastName_;
	std::filesystem::path broadcastFolder_;
	// The folder of every broadcast the library was last read from.
	std::filesystem::path scannedFolder_;
	// The replay each capture the store is writing belongs to, by ticket.
	std::map<uint64_t, uint64_t> writing_;
	// The HEVC encoders that failed while capturing a source, by source, in the order
	// they failed.
	std::map<std::string, std::vector<std::string>> failedHevc_;
	// By source, and not in its entry, which goes when the source is unticked.
	std::map<std::string, std::vector<LeftEncoder>> leftEncoders_;
	bool priorityLogged_ = false;
	// Whether the log says the store falls behind, until a capture finds it caught up.
	bool backlogLogged_ = false;
	bool writesDropped_ = false;
	ReplayStore store_;
};

} // namespace tapeloop::obs
