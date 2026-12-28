// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "core/ReplayExport.hpp"

#include "core/AacConfig.hpp"
#include "core/ExportAudio.hpp"
#include "core/FileIo.hpp"
#include "core/ReplayNames.hpp"
#include "core/ReplayWriter.hpp"

#include <algorithm>
#include <exception>
#include <iterator>
#include <mutex>
#include <stdexcept>
#include <string_view>
#include <system_error>
#include <utility>

namespace tapeloop {
namespace {

// Only Tapeloop writes it, so that a scan deletes no one else's file: a browser saves a
// download in progress as name.mp4.part.
constexpr std::string_view kPartSuffix = ".tapeloop-part";
constexpr int kMaxNameTries = 1000;
constexpr const char *kStopped = "stopped, OBS is closing";

std::filesystem::path partPathOf(const std::filesystem::path &path)
{
	std::filesystem::path part = path;
	part += pathFromUtf8(kPartSuffix);
	return part;
}

bool pathTaken(const std::filesystem::path &path)
{
	std::error_code error;
	const bool found = std::filesystem::exists(path, error);
	// What cannot be checked is taken, so that nothing is written over it.
	return found || error;
}

// The names of the temporary files the exports of this process are writing, for a scan
// to leave alone. Names only, so that two spellings of one folder cannot hide a file.
struct PartsWriting {
	std::mutex mutex;
	std::vector<std::filesystem::path> names;
};

PartsWriting &partsWriting()
{
	static PartsWriting parts;
	return parts;
}

// Marks the temporary files of one export as being written, from before each is
// created until it goes, which is after the export's Leftovers have dealt with the files.
class WritingParts {
public:
	WritingParts() = default;
	~WritingParts()
	{
		PartsWriting &parts = partsWriting();
		const std::lock_guard lock(parts.mutex);
		for (const std::filesystem::path &name : names_) {
			const auto found = std::find(parts.names.begin(), parts.names.end(), name);
			if (found != parts.names.end()) {
				parts.names.erase(found);
			}
		}
	}

	WritingParts(const WritingParts &) = delete;
	WritingParts &operator=(const WritingParts &) = delete;
	WritingParts(WritingParts &&) = delete;
	WritingParts &operator=(WritingParts &&) = delete;

	void add(const std::filesystem::path &part)
	{
		std::filesystem::path name = part.filename();
		names_.reserve(names_.size() + 1);
		PartsWriting &parts = partsWriting();
		const std::lock_guard lock(parts.mutex);
		parts.names.push_back(name);
		names_.push_back(std::move(name));
	}

private:
	std::vector<std::filesystem::path> names_;
};

// Files deleted when it goes, unless kept: what a failed export wrote. Once a file exists,
// nothing here needs memory to follow it to its final name.
class Leftovers {
public:
	Leftovers() = default;
	~Leftovers()
	{
		for (const std::filesystem::path &path : paths_) {
			std::error_code ignored;
			std::filesystem::remove(path, ignored);
		}
	}

	Leftovers(const Leftovers &) = delete;
	Leftovers &operator=(const Leftovers &) = delete;
	Leftovers(Leftovers &&) = delete;
	Leftovers &operator=(Leftovers &&) = delete;

	// Makes room for a file about to be created at path, not deleted until created() says
	// that it is there.
	void expect(std::filesystem::path path)
	{
		paths_.reserve(paths_.size() + 1);
		expected_ = std::move(path);
	}
	void created() noexcept { paths_.push_back(std::move(expected_)); }
	// The last file created has a new name.
	void renamed(std::filesystem::path path) noexcept { paths_.back() = std::move(path); }

	const std::vector<std::filesystem::path> &paths() const noexcept { return paths_; }
	// Lets go of the files and returns them, in the order they were created.
	std::vector<std::filesystem::path> keepAll() noexcept { return std::exchange(paths_, {}); }

private:
	std::vector<std::filesystem::path> paths_;
	std::filesystem::path expected_;
};

// Where each GOP's frames start in frameTimes, and after the last GOP, the end.
std::vector<size_t> gopFrames(const StoredSource &source)
{
	std::vector<size_t> frames{0};
	for (const StoredGop &gop : source.gops) {
		frames.push_back(std::min<size_t>(frames.back() + gop.packetCount, source.frameTimes.size()));
	}
	return frames;
}

struct TimeSpan {
	Nanoseconds from{0};
	Nanoseconds to{0};
};

// What is heard of a GOP in the MP4 files, given what gopFrames() says. It goes on until the
// first frame of the next one, so none is lost where the video has a gap.
TimeSpan soundSpanOf(const StoredSource &source, const std::vector<size_t> &frames, size_t gop)
{
	const Nanoseconds end = endOf(source);
	const size_t next = frames[gop + 1];
	return {std::max(source.in, source.frameTimes[frames[gop]]),
		next < source.frameTimes.size() ? std::min(end, source.frameTimes[next]) : end};
}

// Writes the sound of an MP4 file between its pictures.
class SoundWriter {
public:
	SoundWriter(VideoFileWriter &writer, const AudioFormat &format, ExportAudio audio)
		: writer_(writer),
		  sampleTime_{1, static_cast<int32_t>(format.sampleRate)},
		  audio_(std::move(audio))
	{
	}
	~SoundWriter() = default;

	SoundWriter(const SoundWriter &) = delete;
	SoundWriter &operator=(const SoundWriter &) = delete;
	SoundWriter(SoundWriter &&) = delete;
	SoundWriter &operator=(SoundWriter &&) = delete;

	// What is heard until `end`.
	void add(AudioSlice slice, Nanoseconds end)
	{
		writeUntil(Nanoseconds::max());
		left_ = audio_.add(std::move(slice), end);
		end_ = end;
	}

	// What starts by this time, counted from the start of the file.
	void writeUntil(Nanoseconds time)
	{
		while (!left_.empty() &&
		       rescale(left_.front().sample, sampleTime_, kNanosecondTimebase) <= time.count()) {
			writer_.writeAudio(left_.front().data, left_.front().sample);
			left_ = left_.subspan(1);
		}
	}

	void finish()
	{
		writeUntil(Nanoseconds::max());
		left_ = audio_.finish(end_);
		writeUntil(Nanoseconds::max());
	}

private:
	VideoFileWriter &writer_;
	Rational sampleTime_;
	ExportAudio audio_;
	std::span<const ExportAudio::Packet> left_;
	Nanoseconds end_{0};
};

// Gives the written file the name it was written for, or the next free one if something
// took that name meanwhile, and returns the name. A file that took it is replaced only
// where renameIfFree cannot rename exclusively. A name that is not durable is no failure:
// the file is there, and losing it to a power cut loses a copy that can be made again.
std::filesystem::path publish(const std::filesystem::path &partPath, const std::filesystem::path &target,
			      const std::string &stem, const std::string &extension,
			      const std::vector<std::filesystem::path> &taken)
{
	std::filesystem::path path = target;
	for (int tries = 0; tries < kMaxNameTries; ++tries) {
		if (renameIfFree(partPath, path) != RenameResult::NameTaken) {
			return path;
		}
		path = freeExportPath(target.parent_path(), stem, extension, taken);
	}
	throw std::runtime_error("no free name for " + stem + extension + " in " + utf8FromPath(target.parent_path()));
}

} // namespace

std::vector<Mp4Part> mp4Parts(const StoredSource &source)
{
	std::vector<Mp4Part> parts;
	const std::vector<size_t> frames = gopFrames(source);
	for (size_t gop = 0; gop < source.gops.size(); ++gop) {
		const size_t first = frames[gop];
		const size_t end = frames[gop + 1];
		if (first >= end || source.frameTimes[end - 1] < source.in || source.frameTimes[first] > source.out) {
			continue;
		}
		const VideoCodec codec = source.runs[source.gops[gop].run].codec;
		if (parts.empty() || parts.back().endGop != gop ||
		    source.runs[source.gops[parts.back().firstGop].run].codec != codec) {
			parts.push_back({gop, gop + 1});
		} else {
			parts.back().endGop = gop + 1;
		}
	}
	return parts;
}

std::string mp4Stem(const std::filesystem::path &manifest, const std::string &sourceName)
{
	return safeFileName(utf8FromPath(manifest.stem()) + " - " + sourceName);
}

std::filesystem::path exportFolderOf(const std::filesystem::path &manifest)
{
	return manifest.parent_path() / pathFromUtf8(kExportFolderName);
}

std::filesystem::path freeExportPath(const std::filesystem::path &folder, const std::string &stem,
				     const std::string &extension, const std::vector<std::filesystem::path> &taken)
{
	for (int number = 1; number <= kMaxNameTries; ++number) {
		std::string name = stem;
		if (number > 1) {
			name += " (";
			name += std::to_string(number);
			name += ")";
		}
		name += extension;
		const std::filesystem::path path = folder / pathFromUtf8(name);
		if (!pathTaken(path) && !pathTaken(partPathOf(path)) &&
		    std::find(taken.begin(), taken.end(), path) == taken.end()) {
			return path;
		}
	}
	throw std::runtime_error("no free name for " + stem + extension + " in " + utf8FromPath(folder));
}

bool removeStaleExportPart(const std::filesystem::path &path, std::error_code &error)
{
	error.clear();
	const std::string name = utf8FromPath(path.filename());
	if (!name.ends_with(kPartSuffix)) {
		return false;
	}
	PartsWriting &parts = partsWriting();
	// Held while deleting, so that no export can claim the name between the check and
	// the delete.
	const std::lock_guard lock(parts.mutex);
	if (std::find(parts.names.begin(), parts.names.end(), path.filename()) != parts.names.end()) {
		return false;
	}
	return std::filesystem::remove(path, error);
}

ReplayExporter::ReplayExporter(WriterFactory mp4) : mp4_(std::move(mp4)), worker_([this] { run(); }) {}

ReplayExporter::~ReplayExporter()
{
	stop();
}

bool ReplayExporter::canExport(ExportFormat format) const noexcept
{
	return format == ExportFormat::Replay || static_cast<bool>(mp4_);
}

uint64_t ReplayExporter::exportReplay(ExportRequest request)
{
	Job job;
	job.request = std::move(request);
	job.slot.emplace_back();
	uint64_t ticket = 0;
	{
		const std::lock_guard lock(mutex_);
		ticket = nextTicket_++;
		// The worker would never take it, and waitUntilIdle() would wait for it forever.
		if (stopping_) {
			return ticket;
		}
		job.ticket = ticket;
		jobs_.push_back(std::move(job));
	}
	wake_.notify_one();
	return ticket;
}

std::vector<ExportResult> ReplayExporter::poll()
{
	std::vector<ExportResult> done;
	const std::lock_guard lock(mutex_);
	// The only memory it needs, before any result leaves the list.
	done.reserve(results_.size());
	std::move(results_.begin(), results_.end(), std::back_inserter(done));
	results_.clear();
	return done;
}

std::optional<ExportProgress> ReplayExporter::progress() const
{
	const std::lock_guard lock(progressMutex_);
	if (progress_.ticket == 0) {
		return std::nullopt;
	}
	// The packets done are counted from the GOPs read and the whole from the index, so a
	// GOP that does not match its index cannot take a report past the end.
	return ExportProgress{progress_.ticket, std::min(progress_.packetsDone, progress_.packets), progress_.packets};
}

size_t ReplayExporter::pending() const
{
	const std::lock_guard lock(mutex_);
	return jobs_.size();
}

void ReplayExporter::waitUntilIdle()
{
	std::unique_lock lock(mutex_);
	idle_.wait(lock, [this] { return jobs_.empty(); });
}

void ReplayExporter::stop()
{
	{
		const std::lock_guard lock(mutex_);
		stopping_ = true;
		stop_ = true;
	}
	wake_.notify_all();
	const std::lock_guard lock(joinMutex_);
	if (worker_.joinable()) {
		worker_.join();
	}
}

void ReplayExporter::run() noexcept
{
	lowerThreadIoPriority();
	std::unique_lock lock(mutex_);
	while (true) {
		wake_.wait(lock, [this] { return stopping_ || !jobs_.empty(); });
		if (stopping_) {
			// What was not started is dropped; the one running has stopped already.
			jobs_.clear();
			idle_.notify_all();
			return;
		}
		Job &job = jobs_.front();
		lock.unlock();
		setProgress({job.ticket, 0, 0});
		job.slot.front() = execute(job);
		setProgress({});
		lock.lock();
		results_.splice(results_.end(), job.slot);
		jobs_.pop_front();
		idle_.notify_all();
	}
}

ExportResult ReplayExporter::execute(const Job &job) noexcept
{
	ExportResult result;
	result.ticket = job.ticket;
	try {
		std::shared_ptr<const ReplayIndex> index = job.request.index;
		if (!index) {
			std::optional<ReplayIndex> read = readReplayIndex(job.request.manifest);
			if (!read) {
				throw std::runtime_error("cannot read the replay " +
							 utf8FromPath(job.request.manifest));
			}
			index = std::make_shared<const ReplayIndex>(std::move(*read));
		}
		// Every GOP is read once, so the reader keeps only the last, and nothing once the
		// export is done.
		GopReader reader(0, 0);
		result.files = job.request.format == ExportFormat::Mp4 ? exportMp4(job.request, *index, reader)
								       : exportReplay(job.request, *index, reader);
	} catch (const std::exception &e) {
		result.files.clear();
		try {
			result.error = e.what();
		} catch (...) {
			// Short enough for the string's own buffer, so it needs no memory.
			result.error = "out of memory";
		}
		if (result.error.empty()) {
			result.error = "unknown error";
		}
	} catch (...) {
		result.files.clear();
		result.error = "unknown error";
	}
	return result;
}

std::vector<std::filesystem::path> ReplayExporter::exportMp4(const ExportRequest &request, const ReplayIndex &index,
							     GopReader &reader)
{
	if (!mp4_) {
		throw std::runtime_error("MP4 export is not available here");
	}
	std::vector<std::vector<Mp4Part>> parts;
	std::vector<std::vector<size_t>> frames;
	uint64_t packets = 0;
	for (const StoredSource &source : index.sources) {
		parts.push_back(mp4Parts(source));
		frames.push_back(gopFrames(source));
		for (const Mp4Part &part : parts.back()) {
			for (size_t frame = frames.back()[part.firstGop];
			     frame < frames.back()[part.endGop] && source.frameTimes[frame] <= source.out; ++frame) {
				++packets;
			}
		}
	}
	setPacketCount(packets);

	const std::filesystem::path folder = exportFolderOf(request.manifest);
	std::filesystem::create_directories(folder);
	WritingParts writing;
	Leftovers leftovers;
	for (size_t s = 0; s < index.sources.size(); ++s) {
		const StoredSource &source = index.sources[s];
		const std::string stem = mp4Stem(request.manifest, source.name);
		const std::optional<AudioFormat> format = soundFormat(request, index, reader, s, parts[s], frames[s]);
		for (const Mp4Part &part : parts[s]) {
			size_t gop = part.firstGop;
			std::shared_ptr<const Gop> read = readGop(request, index, reader, s, gop);
			// A file from each GOP that does not fit the one before, such as one of
			// another picture size.
			while (read) {
				const std::filesystem::path target =
					freeExportPath(folder, stem, ".mp4", leftovers.paths());
				const std::filesystem::path partPath = partPathOf(target);
				writing.add(partPath);
				std::unique_ptr<VideoFileWriter> writer = mp4_();
				leftovers.expect(partPath);
				writer->open(partPath, *read, format);
				// Not before: when open fails, a file at the path is not ours.
				leftovers.created();
				// A later file starts at its own keyframe; the first, at the in point,
				// after the frames before it that decoding needs.
				const Nanoseconds firstPicture = read->startTime();
				const Nanoseconds origin = std::max(source.in, firstPicture);
				std::optional<SoundWriter> sound;
				do {
					if (format) {
						const TimeSpan span = soundSpanOf(source, frames[s], gop);
						const StoredAudio::Blocks blocks = readSound(
							request, index, reader, s, gop, read->startTime(), format);
						if (!sound) {
							AudioSlice lead = sliceAudio(blocks, firstPicture, origin);
							sound.emplace(*writer, *format,
								      ExportAudio(*format, firstPicture, origin,
										  std::move(lead)));
						}
						sound->add(sliceAudio(blocks, span.from, span.to), span.to);
					}
					const std::span<const PacketRecord> records = read->packets();
					bool past = false;
					for (size_t packet = 0; packet < records.size() && !past; ++packet) {
						past = records[packet].time > source.out;
						if (!past) {
							const Nanoseconds time = records[packet].time - origin;
							if (sound) {
								sound->writeUntil(time);
							}
							writer->write(*read, packet, time);
							countDone(1);
						}
					}
					read.reset();
					if (!past && ++gop < part.endGop) {
						read = readGop(request, index, reader, s, gop);
					}
				} while (read && writer->fits(*read));
				if (sound) {
					sound->finish();
				}
				writer->finish();
				writer.reset();
				File(partPath, File::Mode::ReadWrite).flush();
				leftovers.renamed(publish(partPath, target, stem, ".mp4", leftovers.paths()));
			}
		}
	}
	return leftovers.keepAll();
}

std::vector<std::filesystem::path> ReplayExporter::exportReplay(const ExportRequest &request, const ReplayIndex &index,
								GopReader &reader)
{
	uint64_t packets = 0;
	for (const StoredSource &source : index.sources) {
		packets += source.frameTimes.size();
	}
	setPacketCount(packets);

	const std::filesystem::path folder = exportFolderOf(request.manifest);
	std::filesystem::create_directories(folder);
	const std::string stem = utf8FromPath(request.manifest.stem());
	WritingParts writing;
	Leftovers leftovers;
	const std::filesystem::path target = freeExportPath(folder, stem, ".tplp", {});
	const std::filesystem::path partPath = partPathOf(target);
	writing.add(partPath);
	leftovers.expect(partPath);
	File file(partPath, File::Mode::CreateNew);
	leftovers.created();

	ReplayIndex copy = index;
	// A replay of its own, which a library holding both lists next to the one it came from.
	copy.id = newReplayId();
	std::vector<uint8_t> chunks;
	uint64_t offset = kManifestIndexOffset;
	for (size_t s = 0; s < index.sources.size(); ++s) {
		std::optional<uint32_t> run;
		for (size_t g = 0; g < index.sources[s].gops.size(); ++g) {
			const std::shared_ptr<const Gop> gop = readGop(request, index, reader, s, g);
			StoredGop &stored = copy.sources[s].gops[g];
			chunks.clear();
			// As in a segment, a run's description comes before its first GOP, for a
			// tool that reads the chunks without the index.
			if (run != stored.run) {
				appendRunChunk(chunks, 0, *gop);
				run = stored.run;
			}
			const ChunkPlace place = appendGopChunk(chunks, 0, *gop);
			const ChunkPlace audio = copyAudio(chunks, request, index, reader, s, g, gopKeyOf(*gop));
			file.writeAt(offset, chunks);
			stored = {kOwnFile,
				  stored.packetCount,
				  offset + place.offset,
				  place.size,
				  place.headerCrc,
				  stored.run,
				  static_cast<uint32_t>(audio.size),
				  audio.headerCrc};
			offset += chunks.size();
			countDone(gop->packets().size());
		}
	}
	file.writeAt(offset, encodeManifestTail(copy, offset));
	file.writeAt(0, encodeManifestHead(copy, request.tags));
	file.flush();
	file.close();
	leftovers.renamed(publish(partPath, target, stem, ".tplp", {}));
	return leftovers.keepAll();
}

std::shared_ptr<const Gop> ReplayExporter::readGop(const ExportRequest &request, const ReplayIndex &index,
						   GopReader &reader, size_t source, size_t gop)
{
	if (stop_) {
		throw std::runtime_error(kStopped);
	}
	const std::weak_ptr<const Gop> live = source < request.live.size() && gop < request.live[source].size()
						      ? request.live[source][gop]
						      : std::weak_ptr<const Gop>();
	std::shared_ptr<const Gop> read = reader.read(request.manifest, index.sources[source], gop, live).gop;
	if (!read) {
		throw std::runtime_error("cannot read the pictures of " + index.sources[source].name + " from " +
					 utf8FromPath(request.manifest.parent_path()));
	}
	return read;
}

StoredAudio ReplayExporter::readAudio(const ExportRequest &request, const ReplayIndex &index, GopReader &reader,
				      size_t source, size_t gop, Nanoseconds firstTime)
{
	if (stop_) {
		throw std::runtime_error(kStopped);
	}
	StoredAudio read = reader.readAudio(request.manifest, index.sources[source], gop, firstTime);
	if (read.failure == GopFailure::Unavailable) {
		throw std::runtime_error("cannot read the audio of " + index.sources[source].name + " from " +
					 utf8FromPath(request.manifest.parent_path()));
	}
	return read;
}

StoredAudio::Blocks ReplayExporter::readSound(const ExportRequest &request, const ReplayIndex &index, GopReader &reader,
					      size_t source, size_t gop, Nanoseconds firstTime,
					      const std::optional<AudioFormat> &format)
{
	const StoredAudio read = readAudio(request, index, reader, source, gop, firstTime);
	StoredAudio::Blocks blocks;
	if (!read.blocks) {
		return blocks;
	}
	for (const std::shared_ptr<const AudioBlock> &block : *read.blocks) {
		const AudioRun &run = block->run();
		const auto config = aacLcConfig(run.format);
		if (config && std::ranges::equal(run.config, *config) && (!format || run.format == *format)) {
			blocks.push_back(block);
		}
	}
	return blocks;
}

std::optional<AudioFormat> ReplayExporter::soundFormat(const ExportRequest &request, const ReplayIndex &index,
						       GopReader &reader, size_t source,
						       const std::vector<Mp4Part> &parts,
						       const std::vector<size_t> &frames)
{
	const StoredSource &stored = index.sources[source];
	for (const Mp4Part &part : parts) {
		for (size_t gop = part.firstGop; gop < part.endGop; ++gop) {
			const StoredAudio::Blocks blocks =
				readSound(request, index, reader, source, gop, stored.frameTimes[frames[gop]], {});
			const TimeSpan span = soundSpanOf(stored, frames, gop);
			const AudioSlice slice = sliceAudio(blocks, span.from, span.to);
			if (!slice.empty()) {
				return slice.run()->format;
			}
		}
	}
	return std::nullopt;
}

ChunkPlace ReplayExporter::copyAudio(std::vector<uint8_t> &chunks, const ExportRequest &request,
				     const ReplayIndex &index, GopReader &reader, size_t source, size_t gop,
				     const GopKey &key)
{
	const StoredAudio read = readAudio(request, index, reader, source, gop, key.firstTime);
	if (!read.blocks) {
		return {};
	}
	// All of it, which can go on after the clip ends.
	return appendAudioChunk(chunks, 0, key, sliceAudio(*read.blocks, key.firstTime, Nanoseconds::max()));
}

void ReplayExporter::setProgress(const ExportProgress &progress)
{
	const std::lock_guard lock(progressMutex_);
	progress_ = progress;
}

void ReplayExporter::setPacketCount(uint64_t packets)
{
	const std::lock_guard lock(progressMutex_);
	progress_.packets = packets;
}

void ReplayExporter::countDone(uint64_t packets)
{
	const std::lock_guard lock(progressMutex_);
	progress_.packetsDone += packets;
}

} // namespace tapeloop
