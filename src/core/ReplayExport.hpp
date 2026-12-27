// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

#include "core/Gop.hpp"
#include "core/GopReader.hpp"
#include "core/MediaTime.hpp"
#include "core/ReplayFormat.hpp"

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <functional>
#include <list>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

namespace tapeloop {

enum class ExportFormat {
	// One per source, by remux, and one more each time the codec or the picture size
	// changed.
	Mp4,
	// One file that plays without the broadcast folder.
	Replay,
};

// Each call may throw std::runtime_error, and the caller then deletes the file, except
// when open fails: open creates it only where none is, and cleans up after itself.
class VideoFileWriter {
public:
	VideoFileWriter() = default;
	virtual ~VideoFileWriter() = default;

	VideoFileWriter(const VideoFileWriter &) = delete;
	VideoFileWriter &operator=(const VideoFileWriter &) = delete;
	VideoFileWriter(VideoFileWriter &&) = delete;
	VideoFileWriter &operator=(VideoFileWriter &&) = delete;

	virtual void open(const std::filesystem::path &path, const Gop &first) = 0;
	// A GOP that cannot go on in the file starts one of its own.
	virtual bool fits(const Gop &gop) const = 0;
	// In decode order. time counts from the file's start and is negative for the
	// frames before it that only serve decoding.
	virtual void write(const Gop &gop, size_t packet, Nanoseconds time) = 0;
	virtual void finish() = 0;
};

// The GOPs with a frame between the in and out points, split where the codec changes.
struct Mp4Part {
	size_t firstGop = 0;
	size_t endGop = 0;
};
std::vector<Mp4Part> mp4Parts(const StoredSource &source);

// "<name> - <source>", for a manifest named <name>.tplp.
std::string mp4Stem(const std::filesystem::path &manifest, const std::string &sourceName);

std::filesystem::path exportFolderOf(const std::filesystem::path &manifest);

// Adds (2), (3) and so on. Throws std::runtime_error when a thousand are taken.
std::filesystem::path freeExportPath(const std::filesystem::path &folder, const std::string &stem,
				     const std::string &extension, const std::vector<std::filesystem::path> &taken);

// False, and the file stays, unless it has the name of an export's temporary file and no
// export of this process is writing it.
bool removeStaleExportPart(const std::filesystem::path &path, std::error_code &error);

struct ExportRequest {
	ExportFormat format = ExportFormat::Mp4;
	std::filesystem::path manifest;
	// Read from the manifest when null.
	std::shared_ptr<const ReplayIndex> index;
	// Per source and per GOP of the index, read instead of the segments while they
	// last.
	std::vector<std::vector<std::weak_ptr<const Gop>>> live;
	std::vector<std::string> tags;
};

struct ExportResult {
	uint64_t ticket = 0;
	std::vector<std::filesystem::path> files;
	// A failed export leaves no file behind.
	std::string error;
};

struct ExportProgress {
	uint64_t ticket = 0;
	uint64_t packetsDone = 0;
	uint64_t packets = 0;
};

// One export at a time, on a thread of its own at low I/O priority. Files are written
// under a temporary name and renamed when they are complete, so a file with its final
// name is always whole. Safe to call from any thread.
class ReplayExporter {
public:
	using WriterFactory = std::function<std::unique_ptr<VideoFileWriter>()>;

	// Without a factory, MP4 exports fail.
	explicit ReplayExporter(WriterFactory mp4 = {});
	~ReplayExporter();

	ReplayExporter(const ReplayExporter &) = delete;
	ReplayExporter &operator=(const ReplayExporter &) = delete;
	ReplayExporter(ReplayExporter &&) = delete;
	ReplayExporter &operator=(ReplayExporter &&) = delete;

	bool canExport(ExportFormat format) const noexcept;
	// The ticket its result will carry. Once stopped, no result does.
	uint64_t exportReplay(ExportRequest request);
	// Running out of memory leaves the results for the next call.
	std::vector<ExportResult> poll();
	std::optional<ExportProgress> progress() const;
	size_t pending() const;
	void waitUntilIdle();
	// Returns once the export running has stopped, with an error and no file. The
	// others report nothing.
	void stop();

private:
	struct Job {
		uint64_t ticket = 0;
		ExportRequest request;
		// Made by the thread that asks, so that finishing it never allocates.
		std::list<ExportResult> slot;
	};

	void run() noexcept;
	ExportResult execute(const Job &job) noexcept;
	std::vector<std::filesystem::path> exportMp4(const ExportRequest &request, const ReplayIndex &index,
						     GopReader &reader);
	std::vector<std::filesystem::path> exportReplay(const ExportRequest &request, const ReplayIndex &index,
							GopReader &reader);
	std::shared_ptr<const Gop> readGop(const ExportRequest &request, const ReplayIndex &index, GopReader &reader,
					   size_t source, size_t gop);
	void setProgress(const ExportProgress &progress);
	void setPacketCount(uint64_t packets);
	void countDone(uint64_t packets);

	WriterFactory mp4_;
	mutable std::mutex mutex_;
	std::condition_variable wake_;
	std::condition_variable idle_;
	// The export running is the first, until it has finished.
	std::deque<Job> jobs_;
	std::list<ExportResult> results_;
	uint64_t nextTicket_ = 1;
	bool stopping_ = false;
	std::atomic<bool> stop_{false};
	// Under a lock of its own, so that progress() reads it whole.
	mutable std::mutex progressMutex_;
	ExportProgress progress_;
	// So that only one stop() joins the worker.
	std::mutex joinMutex_;
	// Last, so that it starts after everything it uses.
	std::thread worker_;
};

} // namespace tapeloop
