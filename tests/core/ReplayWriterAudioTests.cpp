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
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <system_error>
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
using tapeloop::test::slice;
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

// The audio of a run with this configuration, which starts at the time and lasts 427 ms.
void record(AudioRing &ring, Nanoseconds start, std::vector<uint8_t> config)
{
	const auto run =
		std::make_shared<const AudioRun>(AudioRun{AudioCodec::AacLc, kStereo, std::move(config), start});
	const std::vector<uint8_t> data(64, 0x5A);
	ring.startRun(run);
	for (int64_t packet = 0; packet < 20; ++packet) {
		REQUIRE(ring.push({data, run->timeOf(packet * 1024), 1024}));
	}
}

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

constexpr size_t kNoStep = std::numeric_limits<size_t>::max();

std::vector<size_t> writes;
// How many writes and flushes there are before one that fails.
size_t stepsLeft = kNoStep;

void takeStep(FileStep step, uint64_t, size_t size)
{
	if (stepsLeft == 0) {
		throw std::system_error(std::make_error_code(std::errc::no_space_on_device));
	}
	--stepsLeft;
	if (step == FileStep::Write) {
		writes.push_back(size);
	}
}

// Keeps in `writes` the sizes of the writes of every file while it lives. The step numbered
// failing, from 0, fails, and so do those after it.
struct DiskSteps {
	explicit DiskSteps(size_t failing = kNoStep)
	{
		writes.clear();
		stepsLeft = failing;
		tapeloop::setFileHook(takeStep);
	}
	~DiskSteps() { tapeloop::setFileHook(nullptr); }

	DiskSteps(const DiskSteps &) = delete;
	DiskSteps &operator=(const DiskSteps &) = delete;
	DiskSteps(DiskSteps &&) = delete;
	DiskSteps &operator=(DiskSteps &&) = delete;
};

// Every GOP of the replay reads back, and with each the audio these blocks have for it.
void checkReadsBack(const fs::path &manifest, const Gops &gops, const Blocks &blocks)
{
	const std::optional<ReplayIndex> index = readManifest(manifest);
	REQUIRE(index);
	requireReadsBack(manifest, index->sources[0], gops);
	for (size_t i = 0; i < gops.size(); ++i) {
		CAPTURE(i);
		CHECK(sameAudio(readAudioBack(manifest, index->sources[0], i, *gops[i]), sliceAudio(blocks, *gops[i])));
	}
}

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
	record(ring, kVideoStart, {0x11, 0x90});
	record(ring, gops[2]->startTime(), std::vector<uint8_t>(tapeloop::kMaxAudioChunkSize));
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
		const DiskSteps steps;
		ReplayWriter(config).write(captureOf(dir.path(), {recording.addedTo(sourceOf("a", gops))}));
	}
	// The last one is that of the manifest.
	REQUIRE(writes.size() == expected.size() + 1);
	writes.pop_back();
	CHECK(writes == expected);
}

TEST_CASE("a GOP is stored once while no later capture has more of its audio", "[audio]")
{
	const Gops gops = makeGops(4, kFirstFrame);
	Recording recording(kVideoStart - 200ms);
	recording.recordUntil(kVideoStart + 2s);
	// Up to a frame of the last GOP.
	const auto clipUntil = [&gops](size_t frame) {
		const Nanoseconds out = gops.back()->packets()[frame].time;
		return CaptureSource{"a", "Camera a", Clip(gops, gops.front()->startTime(), out)};
	};
	TempDirectory dir;
	ReplayWriter writer;
	const WrittenReplay first = writer.write(captureOf(dir.path(), {recording.addedTo(clipUntil(2))}, "first"));

	CaptureSource source = sourceOf("a", gops);
	SECTION("the same audio")
	{
		source = recording.addedTo(clipUntil(2));
	}
	SECTION("audio that ends before")
	{
		source = recording.addedTo(clipUntil(0));
	}
	SECTION("no audio") {}
	SECTION("audio that goes on for longer but takes more than a chunk may")
	{
		AudioRing ring;
		record(ring, kVideoStart, std::vector<uint8_t>(tapeloop::kMaxAudioChunkSize));
		source.clip.setAudio(ring.clip(Nanoseconds::min(), Nanoseconds::max()));
	}
	const WrittenReplay second = writer.write(captureOf(dir.path(), {source}, "second"));
	CHECK(second.gopsShared == 4);
	CHECK(second.gopsAppended == 0);
	CHECK(second.bytesAppended == 0);

	const std::optional<ReplayIndex> index = readManifest(second.manifest);
	REQUIRE(index);
	requireReadsBack(second.manifest, index->sources[0], gops);
	for (size_t i = 0; i < gops.size(); ++i) {
		const StoredGop &before = first.index.sources[0].gops[i];
		const StoredGop &after = index->sources[0].gops[i];
		CHECK(before.audioSize > 0);
		CHECK(after.offset == before.offset);
		CHECK(after.audioSize == before.audioSize);
		CHECK(after.audioHeaderCrc == before.audioHeaderCrc);
	}
}

TEST_CASE("a GOP is stored again with the audio a later capture has more of", "[audio]")
{
	const Gops gops = makeGops(6, kFirstFrame);
	Recording recording(kVideoStart - 200ms);
	// The encoder still holds back the end of the audio of the third GOP.
	recording.recordUntil(gops[2]->endTime());
	const Blocks early = recording.blocks();
	TempDirectory dir;
	const fs::path segment = dir.path() / "data" / "a-000001.tpls";
	ReplayWriter writer;
	const WrittenReplay first =
		writer.write(captureOf(dir.path(), {recording.addedTo(sourceOf("a", slice(gops, 0, 3)))}, "first"));
	const uint64_t afterFirst = fs::file_size(segment);

	recording.recordUntil(kVideoStart + 2s);
	const Blocks late = recording.blocks();
	REQUIRE(sliceAudio(early, *gops[1]).endTime == sliceAudio(late, *gops[1]).endTime);
	REQUIRE(sliceAudio(early, *gops[2]).endTime < sliceAudio(late, *gops[2]).endTime);
	const WrittenReplay second =
		writer.write(captureOf(dir.path(), {recording.addedTo(sourceOf("a", slice(gops, 1, 6)))}, "second"));
	CHECK(second.gopsShared == 1);
	CHECK(second.gopsAppended == 4);
	CHECK(second.bytesAppended == fs::file_size(segment) - afterFirst);
	CHECK(second.index.sources[0].gops[1].offset == afterFirst);
	CHECK(writer.knownGops() == 6);

	// The new copy is the one that counts from then on.
	const WrittenReplay third =
		writer.write(captureOf(dir.path(), {recording.addedTo(sourceOf("a", gops))}, "third"));
	CHECK(third.gopsShared == 6);
	CHECK(third.bytesAppended == 0);
	CHECK(third.index.sources[0].gops[0].offset == first.index.sources[0].gops[0].offset);
	CHECK(third.index.sources[0].gops[2].offset == afterFirst);

	checkReadsBack(first.manifest, slice(gops, 0, 3), early);
	checkReadsBack(second.manifest, slice(gops, 1, 6), late);
	checkReadsBack(third.manifest, gops, late);
	CHECK(chunksOf(segment).size() == 1 + 2 * 7);
}

TEST_CASE("a GOP stored without audio is stored again once there is some", "[audio]")
{
	const Gops gops = makeGops(4, kFirstFrame);
	CaptureSource silent = sourceOf("a", gops);
	SECTION("none was recorded") {}
	SECTION("it took more than a chunk may")
	{
		AudioRing ring;
		record(ring, kVideoStart, std::vector<uint8_t>(tapeloop::kMaxAudioChunkSize));
		silent.clip.setAudio(ring.clip(Nanoseconds::min(), Nanoseconds::max()));
	}
	TempDirectory dir;
	ReplayWriter writer;
	const WrittenReplay first = writer.write(captureOf(dir.path(), {silent}, "first"));

	// The first two GOPs still have none.
	Recording recording(gops[2]->startTime() + 1ms);
	recording.recordUntil(kVideoStart + 2s);
	const WrittenReplay second =
		writer.write(captureOf(dir.path(), {recording.addedTo(sourceOf("a", gops))}, "second"));
	CHECK(second.gopsShared == 2);
	CHECK(second.gopsAppended == 2);
	checkReadsBack(first.manifest, gops, {});
	checkReadsBack(second.manifest, gops, recording.blocks());
}

TEST_CASE("each replay keeps to the copy of a GOP it was written with", "[audio]")
{
	const Gops gops = makeGops(6, kFirstFrame);
	const fs::path name = "Liga 2026-10-09 21-00";
	TempDirectory dir;
	const fs::path folder = dir.path() / name;
	// Every GOP gets a segment of its own.
	ReplayWriterConfig config;
	config.segmentBytes = tapeloop::kReplayAlignment;
	ReplayWriter writer(config);
	Recording recording(kVideoStart - 200ms);
	recording.recordUntil(gops[2]->endTime());
	writer.write(captureOf(folder, {recording.addedTo(sourceOf("a", slice(gops, 0, 3)))}, "1"));
	recording.recordUntil(kVideoStart + 2s);
	writer.write(captureOf(folder, {recording.addedTo(sourceOf("a", slice(gops, 3, 6)))}, "2"));
	const WrittenReplay all = writer.write(captureOf(folder, {recording.addedTo(sourceOf("a", gops))}, "3"));

	// The third GOP is now after those that follow it.
	std::vector<uint32_t> segments;
	for (const StoredGop &gop : all.index.sources[0].gops) {
		segments.push_back(gop.segment);
	}
	CHECK(segments == std::vector<uint32_t>{1, 2, 7, 4, 5, 6});
	checkReadsBack(all.manifest, gops, recording.blocks());

	const auto intact = [&dir] {
		std::vector<bool> found;
		for (const tapeloop::FoundReplay &replay : tapeloop::scanReplays(dir.path()).replays) {
			found.push_back(replay.intact);
		}
		return found;
	};
	CHECK(intact() == std::vector<bool>{true, true, true});
	fs::remove(folder / "data" / "a-000003.tpls");
	CHECK(intact() == std::vector<bool>{false, true, true});
}

TEST_CASE("a capture that fails while it stores more audio leaves nothing for the next to share", "[audio]")
{
	const Gops gops = makeGops(4, kFirstFrame);
	ReplayWriterConfig config;
	config.writeBytes = 1;
	bool failed = true;
	// Fails in turn each write and flush of a capture, until one gets by without them.
	for (size_t step = 0; failed; ++step) {
		CAPTURE(step);
		REQUIRE(step < 20);
		TempDirectory dir;
		const fs::path segment = dir.path() / "data" / "a-000001.tpls";
		ReplayWriter writer(config);
		Recording recording(kVideoStart - 200ms);
		recording.recordUntil(gops[1]->endTime());
		const Blocks early = recording.blocks();
		const WrittenReplay first = writer.write(
			captureOf(dir.path(), {recording.addedTo(sourceOf("a", slice(gops, 0, 2)))}, "first"));
		const uint64_t afterFirst = fs::file_size(segment);

		recording.recordUntil(kVideoStart + 2s);
		const CaptureSource whole = recording.addedTo(sourceOf("a", gops));
		{
			const DiskSteps steps(step);
			try {
				writer.write(captureOf(dir.path(), {whole}, "second"));
				failed = false;
			} catch (const std::system_error &) {
				CHECK_FALSE(fs::exists(dir.path() / "second.tplp"));
			}
		}
		if (failed) {
			// What it wrote may never have reached the disk.
			fs::resize_file(segment, afterFirst);
		}

		const WrittenReplay third = writer.write(
			captureOf(dir.path(), {recording.addedTo(sourceOf("a", slice(gops, 0, 2)))}, "third"));
		CHECK(third.gopsAppended == (failed ? 2 : 0));
		const WrittenReplay fourth = writer.write(captureOf(dir.path(), {whole}, "fourth"));
		CHECK(fourth.gopsAppended == (failed ? 2 : 0));
		checkReadsBack(first.manifest, slice(gops, 0, 2), early);
		checkReadsBack(third.manifest, slice(gops, 0, 2), recording.blocks());
		checkReadsBack(fourth.manifest, gops, recording.blocks());
	}
}
