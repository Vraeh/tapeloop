// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "core/AudioRing.hpp"
#include "core/AudioSlice.hpp"
#include "core/FileIo.hpp"
#include "core/ReplayFormat.hpp"
#include "core/ReplayWriter.hpp"

#include "FakeAudioEncoder.hpp"
#include "StoredReplays.hpp"
#include "TempDirectory.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

using tapeloop::AudioBlock;
using tapeloop::AudioCodec;
using tapeloop::AudioEncodeStatus;
using tapeloop::AudioFormat;
using tapeloop::AudioRing;
using tapeloop::AudioRun;
using tapeloop::AudioSlice;
using tapeloop::CaptureSource;
using tapeloop::Clip;
using tapeloop::EncodedAudioPacket;
using tapeloop::FileStep;
using tapeloop::Nanoseconds;
using tapeloop::ReplayIndex;
using tapeloop::ReplayWriter;
using tapeloop::ReplayWriterConfig;
using tapeloop::sliceAudio;
using tapeloop::StoredGop;
using tapeloop::StoredSource;
using tapeloop::WrittenReplay;
using tapeloop::test::captureOf;
using tapeloop::test::encodeSilence;
using tapeloop::test::FakeAudioEncoder;
using tapeloop::test::fileBytes;
using tapeloop::test::Gops;
using tapeloop::test::makeGops;
using tapeloop::test::readAudioBack;
using tapeloop::test::readManifest;
using tapeloop::test::requireReadsBack;
using tapeloop::test::RingSink;
using tapeloop::test::sameAudio;
using tapeloop::test::segmentsOf;
using tapeloop::test::sourceOf;
using tapeloop::test::TempDirectory;

namespace fs = std::filesystem;
using namespace std::chrono_literals;

namespace {

using Blocks = std::vector<std::shared_ptr<const AudioBlock>>;

constexpr AudioFormat kStereo{48000, 2, 2};
// Where the video of these tests starts. Its GOPs last 83 ms, about four packets of audio.
constexpr int64_t kFirstFrame = 600;
constexpr Nanoseconds kVideoStart = 10s;

// The audio as it is recorded while captures are taken: its encoder holds the last packets
// back until it has the samples after them.
class Recording {
public:
	explicit Recording(Nanoseconds start) : start_(start)
	{
		REQUIRE(encoder_.start(kStereo, start) == AudioEncodeStatus::Ok);
		ring_.startRun(encoder_.run());
	}

	void recordUntil(Nanoseconds time)
	{
		const auto frames = static_cast<uint32_t>((time - start_).count() * 48 / 1'000'000 - frames_);
		REQUIRE(encodeSilence(encoder_, frames, sink_) == AudioEncodeStatus::Ok);
		REQUIRE(sink_.refused == 0);
		frames_ += frames;
	}

	Blocks blocks() const { return ring_.clip(Nanoseconds::min(), Nanoseconds::max()); }

	// The source with the audio there is now, as a capture takes it.
	CaptureSource addedTo(CaptureSource source) const
	{
		source.clip.setAudio(ring_.clip(source.clip.startTime(), source.clip.endTime()));
		return source;
	}

private:
	Nanoseconds start_;
	FakeAudioEncoder encoder_;
	AudioRing ring_;
	RingSink sink_{ring_};
	int64_t frames_ = 0;
};

// The types of the chunks of a segment, whose numbers have to go up one by one from zero.
std::vector<std::string> chunksOf(const fs::path &segment)
{
	const std::vector<uint8_t> bytes = fileBytes(segment);
	const auto get = [&bytes](size_t at, size_t size) {
		uint64_t value = 0;
		for (size_t i = 0; i < size; ++i) {
			value |= uint64_t{bytes.at(at + i)} << (8 * i);
		}
		return value;
	};
	std::vector<std::string> types;
	size_t at = tapeloop::kReplayAlignment;
	while (at < bytes.size()) {
		CHECK(get(at + 20, 4) == types.size());
		types.emplace_back(bytes.begin() + static_cast<std::ptrdiff_t>(at),
				   bytes.begin() + static_cast<std::ptrdiff_t>(at + 3));
		const size_t end = at + tapeloop::kChunkHeaderSize + static_cast<size_t>(get(at + 8, 8));
		at = (end + tapeloop::kReplayAlignment - 1) / tapeloop::kReplayAlignment * tapeloop::kReplayAlignment;
	}
	CHECK(at == bytes.size());
	return types;
}

std::vector<size_t> writes;

void recordWrite(FileStep step, uint64_t, size_t size)
{
	if (step == FileStep::Write) {
		writes.push_back(size);
	}
}

// The sizes of the writes while it lives, of every file.
struct RecordedWrites {
	RecordedWrites()
	{
		writes.clear();
		tapeloop::setFileHook(recordWrite);
	}
	~RecordedWrites() { tapeloop::setFileHook(nullptr); }

	RecordedWrites(const RecordedWrites &) = delete;
	RecordedWrites &operator=(const RecordedWrites &) = delete;
	RecordedWrites(RecordedWrites &&) = delete;
	RecordedWrites &operator=(RecordedWrites &&) = delete;
};

} // namespace

TEST_CASE("a capture writes the audio of each GOP after it", "[audio]")
{
	const Gops a = makeGops(5, kFirstFrame);
	const Gops b = makeGops(4, kFirstFrame + 10);
	Recording recording(kVideoStart - 200ms);
	recording.recordUntil(kVideoStart + 2s);
	const Blocks blocks = recording.blocks();

	// The clip of a ends after the third frame of its last GOP.
	const auto lastFrames = a.back()->packets();
	const CaptureSource cut = {"a", "Camera a", Clip(a, a.front()->startTime(), lastFrames[2].time)};
	TempDirectory dir;
	const WrittenReplay written = ReplayWriter().write(
		captureOf(dir.path(), {recording.addedTo(cut), recording.addedTo(sourceOf("b", b))}));
	CHECK(written.bytesAppended == fs::file_size(dir.path() / "data" / "a-000001.tpls") +
					       fs::file_size(dir.path() / "data" / "b-000001.tpls"));

	const std::optional<ReplayIndex> index = readManifest(written.manifest);
	REQUIRE(index);
	REQUIRE(index->sources.size() == 2);
	requireReadsBack(written.manifest, index->sources[0], a);
	requireReadsBack(written.manifest, index->sources[1], b);
	for (size_t s = 0; s < 2; ++s) {
		const Gops &gops = s == 0 ? a : b;
		for (size_t i = 0; i < gops.size(); ++i) {
			CAPTURE(s, i);
			const bool cutShort = s == 0 && i + 1 == gops.size();
			const Nanoseconds to = cutShort ? lastFrames[3].time : gops[i]->endTime();
			const AudioSlice heard = sliceAudio(blocks, gops[i]->startTime(), to);
			CHECK(heard.packets.size() > 2);
			CHECK(sameAudio(readAudioBack(written.manifest, index->sources[s], i, *gops[i]), heard));
		}
	}
	const std::vector<std::string> chunks = {"RUN", "GOP", "AUD", "GOP", "AUD", "GOP",
						 "AUD", "GOP", "AUD", "GOP", "AUD"};
	CHECK(chunksOf(dir.path() / "data" / "a-000001.tpls") == chunks);
}

TEST_CASE("the audio of a gap in the video is written with the GOP before it", "[audio]")
{
	Gops gops = makeGops(2, kFirstFrame);
	const Gops after = makeGops(2, kFirstFrame + 40);
	gops.insert(gops.end(), after.begin(), after.end());
	REQUIRE(after.front()->startTime() - gops[1]->endTime() > 400ms);
	Recording recording(kVideoStart - 200ms);
	recording.recordUntil(kVideoStart + 2s);

	TempDirectory dir;
	const WrittenReplay written =
		ReplayWriter().write(captureOf(dir.path(), {recording.addedTo(sourceOf("a", gops))}));
	const std::optional<ReplayIndex> index = readManifest(written.manifest);
	REQUIRE(index);
	const auto audio = [&](size_t i) {
		return readAudioBack(written.manifest, index->sources[0], i, *gops[i]);
	};
	const Blocks blocks = recording.blocks();
	CHECK(sameAudio(audio(0), sliceAudio(blocks, *gops[0])));
	CHECK(sameAudio(audio(1), sliceAudio(blocks, gops[1]->startTime(), gops[2]->startTime())));
	CHECK(sameAudio(audio(2), sliceAudio(blocks, *gops[2])));
	CHECK(sameAudio(audio(3), sliceAudio(blocks, *gops[3])));
}

TEST_CASE("a source or a GOP without audio is written as if there were none", "[audio]")
{
	const Gops gops = makeGops(4, kFirstFrame);
	uint64_t pictures = tapeloop::kReplayAlignment + tapeloop::runChunkSize(*gops.front());
	for (const auto &gop : gops) {
		pictures += tapeloop::gopChunkSize(*gop);
	}
	TempDirectory dir;
	const fs::path segment = dir.path() / "data" / "a-000001.tpls";

	SECTION("nothing was recorded")
	{
		const WrittenReplay written = ReplayWriter().write(captureOf(dir.path(), {sourceOf("a", gops)}));
		CHECK(chunksOf(segment) == std::vector<std::string>{"RUN", "GOP", "GOP", "GOP", "GOP"});
		CHECK(fs::file_size(segment) == pictures);
		for (const StoredGop &gop : written.index.sources[0].gops) {
			CHECK(gop.audioSize == 0);
			CHECK(gop.audioHeaderCrc == 0);
		}
	}

	SECTION("nothing of what was recorded is heard in the clip")
	{
		Recording recording(gops.back()->endTime() + 1ms);
		recording.recordUntil(kVideoStart + 2s);
		CaptureSource source = sourceOf("a", gops);
		source.clip.setAudio(recording.blocks());
		REQUIRE_FALSE(source.clip.audio().empty());
		ReplayWriter().write(captureOf(dir.path(), {source}));
		CHECK(chunksOf(segment) == std::vector<std::string>{"RUN", "GOP", "GOP", "GOP", "GOP"});
		CHECK(fs::file_size(segment) == pictures);
	}

	SECTION("the recording starts and ends inside the clip")
	{
		Recording recording(gops[1]->startTime() + 1ms);
		// The encoder still holds back what is heard in the last GOP.
		recording.recordUntil(gops[3]->startTime() + 20ms);
		const WrittenReplay written =
			ReplayWriter().write(captureOf(dir.path(), {recording.addedTo(sourceOf("a", gops))}));
		CHECK(chunksOf(segment) == std::vector<std::string>{"RUN", "GOP", "GOP", "AUD", "GOP", "AUD", "GOP"});
		const std::optional<ReplayIndex> index = readManifest(written.manifest);
		REQUIRE(index);
		requireReadsBack(written.manifest, index->sources[0], gops);
		CHECK(sameAudio(readAudioBack(written.manifest, index->sources[0], 1, *gops[1]),
				sliceAudio(recording.blocks(), *gops[1])));
	}
}

TEST_CASE("a GOP is written without audio that takes more than a chunk may", "[audio]")
{
	const Gops gops = makeGops(4, kFirstFrame);
	AudioRing ring;
	const std::vector<uint8_t> data(64, 0x5A);
	const auto record = [&](Nanoseconds start, std::vector<uint8_t> config) {
		const auto run = std::make_shared<const AudioRun>(
			AudioRun{AudioCodec::AacLc, kStereo, std::move(config), start});
		ring.startRun(run);
		for (int64_t packet = 0; packet < 20; ++packet) {
			REQUIRE(ring.push({data, run->timeOf(packet * 1024), 1024}));
		}
	};
	record(kVideoStart, {0x11, 0x90});
	record(gops[2]->startTime(), std::vector<uint8_t>(tapeloop::kMaxAudioChunkSize));
	CaptureSource source = sourceOf("a", gops);
	source.clip.setAudio(ring.clip(Nanoseconds::min(), Nanoseconds::max()));

	TempDirectory dir;
	const WrittenReplay written = ReplayWriter().write(captureOf(dir.path(), {source}));
	CHECK(chunksOf(dir.path() / "data" / "a-000001.tpls") ==
	      std::vector<std::string>{"RUN", "GOP", "AUD", "GOP", "AUD", "GOP", "GOP"});
	const std::optional<ReplayIndex> index = readManifest(written.manifest);
	REQUIRE(index);
	requireReadsBack(written.manifest, index->sources[0], gops);
}

TEST_CASE("a GOP never parts from its audio when a segment rolls over", "[audio]")
{
	const Gops gops = makeGops(6, kFirstFrame);
	Recording recording(kVideoStart - 200ms);
	recording.recordUntil(kVideoStart + 2s);
	const Blocks blocks = recording.blocks();
	const uint64_t run = tapeloop::runChunkSize(*gops.front());
	std::vector<uint64_t> sizes;
	for (const auto &gop : gops) {
		const uint64_t audio = tapeloop::audioChunkSize(sliceAudio(blocks, *gop));
		REQUIRE(audio > 0);
		sizes.push_back(tapeloop::gopChunkSize(*gop) + audio);
	}

	ReplayWriterConfig config;
	config.writeBytes = GENERATE(size_t{1}, size_t{8} << 20);
	std::ptrdiff_t inFirst = 0;
	SECTION("two fit exactly")
	{
		config.segmentBytes = tapeloop::kReplayAlignment + run + sizes[0] + sizes[1];
		inFirst = 2;
	}
	SECTION("the second does not fit by a byte")
	{
		config.segmentBytes = tapeloop::kReplayAlignment + run + sizes[0] + sizes[1] - 1;
		inFirst = 1;
	}
	SECTION("the second fits only without its audio")
	{
		config.segmentBytes =
			tapeloop::kReplayAlignment + run + sizes[0] + tapeloop::gopChunkSize(*gops.front());
		inFirst = 1;
	}
	SECTION("one takes more than a segment")
	{
		config.segmentBytes = tapeloop::kReplayAlignment + run + tapeloop::gopChunkSize(*gops.front());
		inFirst = 1;
	}

	TempDirectory dir;
	const WrittenReplay written =
		ReplayWriter(config).write(captureOf(dir.path(), {recording.addedTo(sourceOf("a", gops))}));
	const std::optional<ReplayIndex> index = readManifest(written.manifest);
	REQUIRE(index);
	const StoredSource &source = index->sources[0];
	requireReadsBack(written.manifest, source, gops);
	for (size_t i = 0; i < gops.size(); ++i) {
		CHECK(sameAudio(readAudioBack(written.manifest, source, i, *gops[i]), sliceAudio(blocks, *gops[i])));
	}
	CHECK(std::count_if(source.gops.begin(), source.gops.end(),
			    [](const StoredGop &gop) { return gop.segment == 1; }) == inFirst);
	for (const std::string &name : segmentsOf(dir.path())) {
		CAPTURE(name);
		const fs::path segment = dir.path() / "data" / name;
		const std::vector<std::string> chunks = chunksOf(segment);
		// The run, and then nothing but GOPs with their audio.
		CHECK(chunks.size() % 2 == 1);
		CHECK((fs::file_size(segment) <= config.segmentBytes || chunks.size() == 3));
	}
}

TEST_CASE("a GOP and its audio go to the disk in one write", "[audio]")
{
	const Gops gops = makeGops(3, kFirstFrame);
	Recording recording(kVideoStart - 200ms);
	recording.recordUntil(kVideoStart + 2s);
	std::vector<size_t> expected = {tapeloop::kReplayAlignment};
	for (const auto &gop : gops) {
		expected.push_back(static_cast<size_t>(tapeloop::gopChunkSize(*gop) +
						       tapeloop::audioChunkSize(sliceAudio(recording.blocks(), *gop))));
	}
	expected[1] += static_cast<size_t>(tapeloop::runChunkSize(*gops.front()));
	ReplayWriterConfig config;
	config.writeBytes = 1;
	TempDirectory dir;
	{
		const RecordedWrites recorded;
		ReplayWriter(config).write(captureOf(dir.path(), {recording.addedTo(sourceOf("a", gops))}));
	}
	// The last one is that of the manifest.
	REQUIRE(writes.size() == expected.size() + 1);
	writes.pop_back();
	CHECK(writes == expected);
}

TEST_CASE("a GOP several replays use is stored once with its audio", "[audio]")
{
	const Gops gops = makeGops(4, kFirstFrame);
	Recording recording(kVideoStart - 200ms);
	recording.recordUntil(kVideoStart + 2s);
	TempDirectory dir;
	ReplayWriter writer;
	const WrittenReplay first =
		writer.write(captureOf(dir.path(), {recording.addedTo(sourceOf("a", gops))}, "first"));
	const WrittenReplay second =
		writer.write(captureOf(dir.path(), {recording.addedTo(sourceOf("a", gops))}, "second"));
	CHECK(second.gopsShared == 4);
	CHECK(second.gopsAppended == 0);
	CHECK(second.bytesAppended == 0);
	const std::optional<ReplayIndex> index = readManifest(second.manifest);
	REQUIRE(index);
	for (size_t i = 0; i < gops.size(); ++i) {
		CHECK(index->sources[0].gops[i].offset == first.index.sources[0].gops[i].offset);
		CHECK(sameAudio(readAudioBack(second.manifest, index->sources[0], i, *gops[i]),
				sliceAudio(recording.blocks(), *gops[i])));
	}
}
