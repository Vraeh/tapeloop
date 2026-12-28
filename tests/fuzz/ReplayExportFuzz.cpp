// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "core/GopReader.hpp"
#include "core/MediaTime.hpp"
#include "core/ReplayExport.hpp"
#include "core/ReplayWriter.hpp"
#include "decode/FFmpegVersion.hpp"
#include "decode/Mp4Writer.hpp"

#include "../core/TempDirectory.hpp"
#include "FuzzInput.hpp"
#include "StoredReplay.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <system_error>
#include <vector>

using tapeloop::AudioFormat;
using tapeloop::AudioSlice;
using tapeloop::ExportFormat;
using tapeloop::ExportRequest;
using tapeloop::ExportResult;
using tapeloop::Gop;
using tapeloop::GopReader;
using tapeloop::Nanoseconds;
using tapeloop::ReplayExporter;
using tapeloop::ReplayIndex;
using tapeloop::StoredAudio;
using tapeloop::StoredGop;
using tapeloop::VideoFileWriter;
using tapeloop::decode::Mp4Writer;
using tapeloop::fuzz::FuzzInput;
using tapeloop::fuzz::require;
using tapeloop::fuzz::sameAudio;
using tapeloop::test::TempDirectory;

namespace {

// Writes MP4 files, their sound as a muxer that knows nothing of times needs it: whole packets
// one after another from right before the first frame, and at least one.
class CheckedMp4Writer final : public VideoFileWriter {
public:
	void open(const std::filesystem::path &path, const Gop &first, const std::optional<AudioFormat> &audio) override
	{
		mp4_.open(path, first, audio);
		audio_ = audio;
		firstPicture_.reset();
		first_.reset();
		last_.reset();
	}

	bool fits(const Gop &gop) const override { return mp4_.fits(gop); }

	void write(const Gop &gop, size_t packet, Nanoseconds time) override
	{
		if (!firstPicture_) {
			firstPicture_ = time;
		}
		mp4_.write(gop, packet, time);
	}

	void writeAudio(std::span<const uint8_t> packet, int64_t sample) override
	{
		require(audio_ && !packet.empty());
		if (last_) {
			require(sample > *last_ && (sample - *last_) % kPacketSamples == 0);
		} else {
			first_ = sample;
		}
		last_ = sample;
		mp4_.writeAudio(packet, sample);
	}

	void finish() override
	{
		require(first_.has_value() == audio_.has_value());
		if (audio_ && firstPicture_) {
			const int64_t picture = tapeloop::rescale(firstPicture_->count(), tapeloop::kNanosecondTimebase,
								  {1, static_cast<int32_t>(audio_->sampleRate)});
			require(*first_ <= picture - kPacketSamples && *first_ > picture - 2 * kPacketSamples);
		}
		mp4_.finish();
	}

private:
	static constexpr int64_t kPacketSamples = 1024;

	Mp4Writer mp4_;
	std::optional<AudioFormat> audio_;
	std::optional<Nanoseconds> firstPicture_;
	std::optional<int64_t> first_;
	std::optional<int64_t> last_;
};

// A replay exported again holds the frames of the one it came from, and all of them read. So
// does its audio, but that of the GOPs whose own cannot be read is left out.
void checkExportedReplay(const std::filesystem::path &exported, const std::filesystem::path &manifest,
			 const ReplayIndex &original)
{
	const std::optional<ReplayIndex> index = tapeloop::readReplayIndex(exported);
	require(index && index->sources.size() == original.sources.size());
	GopReader reader(0);
	GopReader originalReader(0);
	for (size_t s = 0; s < index->sources.size(); ++s) {
		const tapeloop::StoredSource &source = index->sources[s];
		require(source.frameTimes == original.sources[s].frameTimes && source.in == original.sources[s].in &&
			source.out == original.sources[s].out);
		for (size_t gop = 0; gop < source.gops.size(); ++gop) {
			const StoredGop &stored = source.gops[gop];
			const auto read = reader.read(exported, source, gop, {});
			require(static_cast<bool>(read));

			const StoredAudio before = originalReader.readAudio(manifest, original.sources[s], gop);
			const StoredAudio after = reader.readAudio(exported, source, gop);
			require(!after.failure);
			AudioSlice kept;
			if (before.blocks) {
				kept = sliceAudio(*before.blocks, read.gop->startTime(), Nanoseconds::max());
			}
			require((after.blocks != nullptr) == !kept.empty() && (stored.audioSize > 0) == !kept.empty());
			require(kept.empty() ||
				sameAudio(sliceAudio(*after.blocks, read.gop->startTime(), Nanoseconds::max()), kept));
		}
	}
}

} // namespace

extern "C" int LLVMFuzzerInitialize(int *, char ***)
{
	// The parsers report every broken bitstream, which would bury what the fuzzer prints.
	tapeloop::decode::quietFFmpegLog();
	return 0;
}

// A replay written from the input, its bitstreams the input's own, damaged and its CRCs
// computed again as the input says, exported as a replay found on disk is: to MP4 files
// through FFmpeg's parsers and muxer, or to a self-contained replay. Whatever the files
// hold, nothing reads or writes outside its memory, an export that succeeds leaves the
// files it reports, and one that fails leaves none.
extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
	FuzzInput input(data, size);
	const TempDirectory folder;
	ExportRequest request;
	const tapeloop::fuzz::StoredReplay replay = tapeloop::fuzz::writeStoredReplay(input, folder.path());
	request.manifest = replay.manifest;
	request.format = input.flag() ? ExportFormat::Replay : ExportFormat::Mp4;
	const std::optional<ReplayIndex> original = tapeloop::readReplayIndex(request.manifest);

	std::vector<ExportResult> results;
	{
		ReplayExporter exporter([] { return std::make_unique<CheckedMp4Writer>(); });
		exporter.exportReplay(request);
		exporter.waitUntilIdle();
		results = exporter.poll();
	}
	require(results.size() == 1);
	const ExportResult &result = results.front();
	require(result.error.empty() || result.files.empty());
	// What cannot be read cannot be exported, and what was not damaged can be copied. An MP4
	// file also needs bitstreams that the parsers take.
	require(original || !result.error.empty());
	require(replay.damaged || request.format != ExportFormat::Replay || result.error.empty());

	std::error_code error;
	const std::filesystem::path exports = tapeloop::exportFolderOf(request.manifest);
	for (const std::filesystem::directory_entry &entry : std::filesystem::directory_iterator(exports, error)) {
		require(std::find(result.files.begin(), result.files.end(), entry.path()) != result.files.end());
	}
	for (const std::filesystem::path &file : result.files) {
		require(std::filesystem::file_size(file, error) > 0 && !error);
	}
	if (request.format == ExportFormat::Replay && result.error.empty()) {
		require(result.files.size() == 1);
		checkExportedReplay(result.files.front(), request.manifest, *original);
	}
	return 0;
}
