// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "core/ReplayExport.hpp"

#include "core/AacConfig.hpp"
#include "core/AudioSlice.hpp"
#include "core/FileIo.hpp"
#include "core/GopReader.hpp"
#include "core/MediaTime.hpp"
#include "core/ReplayFormat.hpp"
#include "core/ReplayLibrary.hpp"
#include "core/ReplayWriter.hpp"

#include "AllocationCounter.hpp"
#include "AudioRecording.hpp"
#include "ClaimHookScope.hpp"
#include "StoredReplays.hpp"
#include "TempDirectory.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

using tapeloop::AudioFormat;
using tapeloop::CaptureSource;
using tapeloop::Clip;
using tapeloop::ExportFormat;
using tapeloop::ExportRequest;
using tapeloop::ExportResult;
using tapeloop::File;
using tapeloop::Gop;
using tapeloop::GopReader;
using tapeloop::Nanoseconds;
using tapeloop::ReplayExporter;
using tapeloop::ReplayIndex;
using tapeloop::ReplayWriter;
using tapeloop::StoredGop;
using tapeloop::StoredSource;
using tapeloop::VideoCodec;
using tapeloop::WrittenReplay;
using tapeloop::test::captureOf;
using tapeloop::test::FakeAudioEncoder;
using tapeloop::test::Gops;
using tapeloop::test::kStereo;
using tapeloop::test::makeGops;
using tapeloop::test::Recording;
using tapeloop::test::sameAudio;
using tapeloop::test::sameGop;
using tapeloop::test::sourceOf;
using tapeloop::test::TempDirectory;

namespace fs = std::filesystem;
using namespace std::chrono_literals;

namespace {

struct WrittenSound {
	std::vector<uint8_t> packet;
	int64_t sample = 0;
	// How many frames of the file were written before it.
	size_t frames = 0;
};

struct WrittenFile {
	fs::path path;
	VideoCodec codec = VideoCodec::H264;
	std::vector<int64_t> pts;
	std::vector<Nanoseconds> times;
	bool finished = false;
	std::optional<AudioFormat> audio;
	std::vector<WrittenSound> sound;
};

// Holds an export at one of its packets until the test lets it go on.
class Pause {
public:
	explicit Pause(int at) : at_(at) {}

	void reach(int packet)
	{
		if (packet != at_) {
			return;
		}
		std::unique_lock lock(mutex_);
		reached_ = true;
		changed_.notify_all();
		changed_.wait(lock, [this] { return released_; });
	}
	void waitUntilReached()
	{
		std::unique_lock lock(mutex_);
		changed_.wait(lock, [this] { return reached_; });
	}
	void release()
	{
		{
			const std::lock_guard lock(mutex_);
			released_ = true;
		}
		changed_.notify_all();
	}

private:
	std::mutex mutex_;
	std::condition_variable changed_;
	int at_;
	bool reached_ = false;
	bool released_ = false;
};

// Counts the packets of an export over all its files, and holds it or fails at one of them.
struct PacketCount {
	int failAt = -1;
	Pause *pause = nullptr;
	int written = 0;

	void next()
	{
		if (pause != nullptr) {
			pause->reach(written);
		}
		if (written++ == failAt) {
			throw std::runtime_error("no space left on the disk");
		}
	}
};

// Records what an MP4 export hands over, and writes a byte so the file exists. The GOP
// starting at pts splitAt does not fit the file before it. After each GOP it takes gopTime.
class RecordingWriter final : public tapeloop::VideoFileWriter {
public:
	RecordingWriter(std::vector<WrittenFile> &files, PacketCount &pictures, PacketCount &sound, int64_t splitAt,
			std::chrono::milliseconds gopTime)
		: files_(files),
		  pictures_(pictures),
		  sound_(sound),
		  splitAt_(splitAt),
		  gopTime_(gopTime)
	{
	}

	void open(const fs::path &path, const Gop &first, const std::optional<AudioFormat> &audio) override
	{
		files_.push_back({path, first.codec(), {}, {}, false, audio, {}});
		const uint8_t byte = 1;
		File(path, File::Mode::CreateNew).writeAt(0, {&byte, 1});
	}
	bool fits(const Gop &gop) const override { return gop.packets().front().pts != splitAt_; }
	void write(const Gop &gop, size_t packet, Nanoseconds time) override
	{
		pictures_.next();
		files_.back().pts.push_back(gop.packets()[packet].pts);
		files_.back().times.push_back(time);
		if (packet + 1 == gop.packets().size()) {
			std::this_thread::sleep_for(gopTime_);
		}
	}
	void writeAudio(std::span<const uint8_t> packet, int64_t sample) override
	{
		sound_.next();
		WrittenFile &file = files_.back();
		file.sound.push_back({{packet.begin(), packet.end()}, sample, file.pts.size()});
	}
	void finish() override { files_.back().finished = true; }

private:
	std::vector<WrittenFile> &files_;
	PacketCount &pictures_;
	PacketCount &sound_;
	int64_t splitAt_;
	std::chrono::milliseconds gopTime_;
};

// Writes a byte, and when the file is done takes the name it is meant for, as another
// program could just before the export publishes it.
class NameTakingWriter final : public tapeloop::VideoFileWriter {
public:
	void open(const fs::path &path, const Gop &, const std::optional<AudioFormat> &) override
	{
		part_ = path;
		const uint8_t byte = 1;
		File(path, File::Mode::CreateNew).writeAt(0, {&byte, 1});
	}
	bool fits(const Gop &) const override { return true; }
	void write(const Gop &, size_t, Nanoseconds) override {}
	void writeAudio(std::span<const uint8_t>, int64_t) override {}
	void finish() override
	{
		const uint8_t byte = 2;
		File(fs::path(part_).replace_extension(), File::Mode::CreateNew).writeAt(0, {&byte, 1});
	}

private:
	fs::path part_;
};

// Finds its path taken, as when another OBS exporting the same replay gets there first,
// and fails as a writer that creates its file only where none is.
class TakenPathWriter final : public tapeloop::VideoFileWriter {
public:
	void open(const fs::path &path, const Gop &, const std::optional<AudioFormat> &) override
	{
		const uint8_t byte = 3;
		File(path, File::Mode::CreateNew).writeAt(0, {&byte, 1});
		throw std::runtime_error("a file is already at " + tapeloop::utf8FromPath(path));
	}
	bool fits(const Gop &) const override { return true; }
	void write(const Gop &, size_t, Nanoseconds) override {}
	void writeAudio(std::span<const uint8_t>, int64_t) override {}
	void finish() override {}
};

ReplayExporter::WriterFactory recording(std::vector<WrittenFile> &files, int failAt = -1, Pause *pause = nullptr,
					int64_t splitAt = -1, std::chrono::milliseconds gopTime = {},
					PacketCount sound = {})
{
	auto counts = std::make_shared<std::pair<PacketCount, PacketCount>>(PacketCount{failAt, pause}, sound);
	return [&files, counts, splitAt, gopTime] {
		return std::make_unique<RecordingWriter>(files, counts->first, counts->second, splitAt, gopTime);
	};
}

// The same, for one that fails or is held at a packet of the sound.
ReplayExporter::WriterFactory recordingSound(std::vector<WrittenFile> &files, int failAt, Pause *pause = nullptr)
{
	return recording(files, -1, nullptr, -1, {}, {failAt, pause});
}

// Makes one allocation of the thread that creates a file fail, after skip others made once
// it asks for the file.
struct MemoryFailure {
	size_t skip = 0;
	std::optional<tapeloop::test::AllocationFailure> failure;
};
MemoryFailure memoryFailure;

int failOnceCreated(std::string_view call, const fs::path &)
{
	if (call == "create") {
		memoryFailure.failure.emplace(memoryFailure.skip);
	}
	return 0;
}

// Creates the half-written file of an export right before the export does, as another OBS
// exporting the same replay could.
int takePartFile(std::string_view call, const fs::path &path)
{
	if (call == "create" && path.extension() == ".tapeloop-part") {
		std::ofstream(path, std::ios::binary) << "theirs";
	}
	return 0;
}

#ifndef _WIN32

int failDirectoryFlush(std::string_view call, const fs::path &)
{
	return call == "directory flush" ? EIO : 0;
}

#endif

// For an export of 20 GOPs that a test stops. Nothing outside the exporter shows when the
// export running can see the request, but it looks for it before each GOP. At this pace it
// keeps looking for almost five seconds, and ends once it sees it.
constexpr std::chrono::milliseconds kStoppedGopTime{250};

ExportResult exportOnce(ReplayExporter &exporter, ExportRequest request)
{
	const uint64_t ticket = exporter.exportReplay(std::move(request));
	exporter.waitUntilIdle();
	std::vector<ExportResult> results = exporter.poll();
	REQUIRE(results.size() == 1);
	CHECK(results.front().ticket == ticket);
	CHECK_FALSE(exporter.progress());
	return results.front();
}

ExportRequest requestFor(const WrittenReplay &written, ExportFormat format)
{
	ExportRequest request;
	request.format = format;
	request.manifest = written.manifest;
	return request;
}

// Stops an exporter while a writer holds its export, and lets the export go on once it can see
// that. An exporter drops what is asked for from then on.
void stopHeld(ReplayExporter &exporter, Pause &pause, const ExportRequest &request)
{
	std::thread stopping([&exporter] { exporter.stop(); });
	size_t pending = 0;
	do {
		pending = exporter.pending();
		exporter.exportReplay(request);
		std::this_thread::sleep_for(1ms);
	} while (exporter.pending() > pending);
	pause.release();
	stopping.join();
}

std::vector<std::string> namesIn(const fs::path &folder)
{
	std::vector<std::string> names;
	for (const auto &entry : fs::directory_iterator(folder)) {
		names.push_back(tapeloop::utf8FromPath(entry.path().filename()));
	}
	std::sort(names.begin(), names.end());
	return names;
}

// A source whose clip starts at the third frame of its first GOP and ends at the fourth
// of its last.
CaptureSource trimmed(const std::string &key, const Gops &gops)
{
	return {key, "Camera " + key, Clip(gops, gops.front()->packets()[2].time, gops.back()->packets()[3].time)};
}

int64_t samplesIn(Nanoseconds time)
{
	return tapeloop::rescale(time.count(), tapeloop::kNanosecondTimebase, {1, 48000});
}

// The packets that play these spans of a recording, in turn.
std::vector<std::vector<uint8_t>> packetsOf(const Recording &audio,
					    const std::vector<std::pair<Nanoseconds, Nanoseconds>> &spans)
{
	std::vector<std::vector<uint8_t>> packets;
	for (const auto &[from, to] : spans) {
		for (const auto &packet : tapeloop::sliceAudio(audio.blocks(), from, to).packets) {
			packets.emplace_back(packet.data.begin(), packet.data.end());
		}
	}
	return packets;
}

// Checks that a file that plays [start, end) of a replay has exactly these packets, each when
// it was recorded, and silence in the rest. The sound starts with the pictures of the file.
void checkSound(const WrittenFile &file, const std::vector<std::vector<uint8_t>> &packets, Nanoseconds start,
		Nanoseconds end)
{
	const std::vector<uint8_t> silence = tapeloop::silentAacPacket(kStereo);
	REQUIRE(file.audio == kStereo);
	REQUIRE_FALSE(file.sound.empty());
	// What is heard at the start is decoded after the packet before it.
	REQUIRE_FALSE(file.times.empty());
	CHECK(file.sound.front().sample > samplesIn(file.times.front()) - 2048);
	CHECK(file.sound.front().sample <= samplesIn(file.times.front()) - 1024);
	size_t next = 0;
	for (size_t i = 0; i < file.sound.size(); ++i) {
		const WrittenSound &sound = file.sound[i];
		CAPTURE(i, sound.sample);
		CHECK((i == 0 || sound.sample == file.sound[i - 1].sample + 1024));
		if (sound.packet == silence) {
			continue;
		}
		REQUIRE(next < packets.size());
		CHECK(sound.packet == packets[next++]);
		const auto held = FakeAudioEncoder::heldSamples(sound.packet);
		REQUIRE(held);
		CHECK(std::abs(samplesIn(held->runStart - start) + held->first - sound.sample) <= 512 + 1);
	}
	CHECK(next == packets.size());
	const int64_t last = file.sound.back().sample;
	CHECK(last < samplesIn(end - start));
	CHECK(last + 1024 >= samplesIn(end - start));
}

} // namespace

TEST_CASE("an MP4 export has a part for each codec of a source, from its in point to its out point")
{
	TempDirectory dir;
	Gops gops = makeGops(2);
	const Gops hevc = makeGops(2, 10, VideoCodec::Hevc, nullptr);
	gops.insert(gops.end(), hevc.begin(), hevc.end());
	const WrittenReplay written = ReplayWriter().write(captureOf(dir.path(), {trimmed("a", gops)}));
	const StoredSource &source = written.index.sources.front();
	const std::vector<tapeloop::Mp4Part> parts = tapeloop::mp4Parts(source);
	REQUIRE(parts.size() == 2);
	CHECK(parts[0].firstGop == 0);
	CHECK(parts[0].endGop == 2);
	CHECK(parts[1].firstGop == 2);
	CHECK(parts[1].endGop == 4);

	// A GOP wholly before the in point or after the out point has no part.
	StoredSource narrow = source;
	narrow.in = narrow.frameTimes[5];
	narrow.out = narrow.frameTimes[9];
	REQUIRE(tapeloop::mp4Parts(narrow).size() == 1);
	CHECK(tapeloop::mp4Parts(narrow).front().firstGop == 1);
	CHECK(tapeloop::mp4Parts(narrow).front().endGop == 2);
}

TEST_CASE("an MP4 part after a change of codec starts at its own first frame")
{
	TempDirectory dir;
	Gops gops = makeGops(2);
	const Gops hevc = makeGops(2, 10, VideoCodec::Hevc, nullptr);
	gops.insert(gops.end(), hevc.begin(), hevc.end());
	const WrittenReplay written = ReplayWriter().write(captureOf(dir.path(), {trimmed("a", gops)}));
	std::vector<WrittenFile> files;
	ReplayExporter exporter(recording(files));
	REQUIRE(exportOnce(exporter, requestFor(written, ExportFormat::Mp4)).error.empty());
	REQUIRE(files.size() == 2);
	CHECK(files[0].codec == VideoCodec::H264);
	CHECK(files[0].times[2] == Nanoseconds{0});
	CHECK(files[1].codec == VideoCodec::Hevc);
	REQUIRE(files[1].times.size() == 9);
	CHECK(files[1].times.front() == Nanoseconds{0});
	CHECK(files[1].times.back() == hevc.back()->packets()[3].time - hevc.front()->startTime());
}

TEST_CASE("an MP4 part goes on in a new file from a GOP that does not fit the one before")
{
	TempDirectory dir;
	const Gops gops = makeGops(4);
	const WrittenReplay written = ReplayWriter().write(captureOf(dir.path(), {trimmed("a", gops)}));
	REQUIRE(tapeloop::mp4Parts(written.index.sources.front()).size() == 1);
	std::vector<WrittenFile> files;
	ReplayExporter exporter(recording(files, -1, nullptr, gops[2]->packets().front().pts));
	const ExportResult result = exportOnce(exporter, requestFor(written, ExportFormat::Mp4));
	REQUIRE(result.error.empty());
	REQUIRE(files.size() == 2);
	REQUIRE(result.files.size() == 2);
	CHECK(files[0].finished);
	REQUIRE(files[0].times.size() == 10);
	CHECK(files[0].times[2] == Nanoseconds{0});
	// The next file starts at its own keyframe and goes on to the out point.
	CHECK(files[1].finished);
	REQUIRE(files[1].times.size() == 9);
	CHECK(files[1].times.front() == Nanoseconds{0});
	CHECK(files[1].times.back() == gops[3]->packets()[3].time - gops[2]->startTime());
	CHECK(namesIn(dir.path() / "Export") ==
	      std::vector<std::string>{"2026-10-09 21-05-42 - Camera a (2).mp4", "2026-10-09 21-05-42 - Camera a.mp4"});
}

TEST_CASE("an MP4 export has the sound of a source from its in point to its out point", "[audio]")
{
	TempDirectory dir;
	const Gops gops = makeGops(4);
	Recording audio(gops.front()->startTime() - 1s, true);
	audio.recordUntil(gops.back()->endTime() + 1s);
	const CaptureSource source = audio.addedTo(trimmed("a", gops));
	const WrittenReplay written = ReplayWriter().write(captureOf(dir.path(), {source}));
	std::vector<WrittenFile> files;
	ReplayExporter exporter(recording(files));
	REQUIRE(exportOnce(exporter, requestFor(written, ExportFormat::Mp4)).error.empty());
	REQUIRE(files.size() == 1);
	const WrittenFile &file = files.front();
	const Nanoseconds end = source.clip.endTime();
	const auto packets = packetsOf(audio, {{gops.front()->startTime(), end}});
	checkSound(file, packets, source.clip.in(), end);
	CHECK(file.sound.size() == packets.size());

	// A player reads the file as it goes, so what plays together is written together.
	for (const WrittenSound &sound : file.sound) {
		CAPTURE(sound.sample, sound.frames);
		CHECK((sound.frames == 0 || sound.sample > samplesIn(file.times[sound.frames - 1])));
		CHECK((sound.frames == file.times.size() || sound.sample <= samplesIn(file.times[sound.frames])));
	}
}

TEST_CASE("the sound of an MP4 export goes on where its video has a gap", "[audio]")
{
	TempDirectory dir;
	Gops gops = makeGops(2);
	const Gops after = makeGops(2, 30);
	gops.insert(gops.end(), after.begin(), after.end());
	Recording audio(gops.front()->startTime() - 1s, true);
	audio.recordUntil(gops.back()->endTime() + 1s);
	const CaptureSource source = audio.addedTo(trimmed("a", gops));
	const WrittenReplay written = ReplayWriter().write(captureOf(dir.path(), {source}));
	const Nanoseconds first = gops.front()->startTime();
	const Nanoseconds in = source.clip.in();
	const Nanoseconds end = source.clip.endTime();
	std::vector<WrittenFile> files;

	SECTION("in one file")
	{
		ReplayExporter exporter(recording(files));
		REQUIRE(exportOnce(exporter, requestFor(written, ExportFormat::Mp4)).error.empty());
		REQUIRE(files.size() == 1);
		checkSound(files[0], packetsOf(audio, {{first, end}}), in, end);
		CHECK(files[0].sound.size() == packetsOf(audio, {{first, end}}).size());
	}

	SECTION("in the file before it, if another starts after it")
	{
		ReplayExporter exporter(recording(files, -1, nullptr, gops[2]->packets().front().pts));
		REQUIRE(exportOnce(exporter, requestFor(written, ExportFormat::Mp4)).error.empty());
		REQUIRE(files.size() == 2);
		const Nanoseconds next = gops[2]->startTime();
		checkSound(files[0], packetsOf(audio, {{first, next}}), in, next);
		checkSound(files[1], packetsOf(audio, {{next, end}}), next, end);
	}
}

TEST_CASE("an MP4 export is silent where the replay has no sound", "[audio]")
{
	TempDirectory dir;
	Gops gops = makeGops(6);
	const Gops hevc = makeGops(2, 30, VideoCodec::Hevc, nullptr);
	gops.insert(gops.end(), hevc.begin(), hevc.end());
	const Nanoseconds in = gops.front()->startTime();
	const Nanoseconds second = hevc.front()->startTime();
	Recording audio(gops[1]->startTime() + 20ms, true);
	const auto exportOf = [&](const CaptureSource &source, std::vector<WrittenFile> &files) {
		const WrittenReplay written = ReplayWriter().write(captureOf(dir.path(), {source}));
		ReplayExporter exporter(recording(files));
		REQUIRE(exportOnce(exporter, requestFor(written, ExportFormat::Mp4)).error.empty());
		REQUIRE(files.size() == 2);
	};
	std::vector<WrittenFile> files;

	SECTION("before it starts, after it ends and between two runs")
	{
		const Nanoseconds end = gops[2]->startTime() + 30ms;
		audio.recordUntil(end);
		audio.startRun(gops[4]->startTime() + 10ms);
		audio.recordUntil(gops[5]->startTime());
		audio.startRun(gops.back()->endTime() + 1s);
		exportOf(audio.addedTo(sourceOf("a", gops)), files);
		checkSound(files[0], packetsOf(audio, {{in, end}, {end, second}}), in, second);
		checkSound(files[1], {}, second, gops.back()->endTime());
	}

	SECTION("in the first file, if only a later one has any")
	{
		audio.startRun(second + 40ms);
		audio.recordUntil(gops.back()->endTime() + 1s);
		exportOf(audio.addedTo(sourceOf("a", gops)), files);
		checkSound(files[0], {}, in, second);
		const Nanoseconds end = gops.back()->endTime();
		checkSound(files[1], packetsOf(audio, {{second, end}}), second, end);
	}

	SECTION("where its format is not that of the first sound")
	{
		const Nanoseconds end = gops[2]->startTime();
		audio.recordUntil(end);
		audio.startRun(gops[3]->startTime(), {48000, 1, 1});
		audio.recordUntil(gops[4]->startTime());
		audio.startRun(gops[5]->startTime());
		audio.recordUntil(gops.back()->endTime() + 1s);
		exportOf(audio.addedTo(sourceOf("a", gops)), files);
		checkSound(files[0], packetsOf(audio, {{in, end}, {gops[5]->startTime(), second}}), in, second);
	}
}

TEST_CASE("an MP4 export has the sound of its pictures before the in point, if there is any", "[audio]")
{
	TempDirectory dir;
	const Gops gops = makeGops(3);
	const Nanoseconds first = gops.front()->startTime();
	const Nanoseconds in = gops.front()->packets()[4].time;
	const Nanoseconds end = gops.back()->endTime();
	const CaptureSource source{"a", "Camera a", Clip(gops, in, gops.back()->packets()[4].time)};
	const auto check = [&](const Recording &audio, const std::vector<std::vector<uint8_t>> &packets) {
		const WrittenReplay written = ReplayWriter().write(captureOf(dir.path(), {audio.addedTo(source)}));
		std::vector<WrittenFile> files;
		ReplayExporter exporter(recording(files));
		REQUIRE(exportOnce(exporter, requestFor(written, ExportFormat::Mp4)).error.empty());
		REQUIRE(files.size() == 1);
		REQUIRE(files[0].times.front() == first - in);
		checkSound(files[0], packets, in, end);
	};

	SECTION("all of it")
	{
		Recording audio(first - 1s, true);
		audio.recordUntil(end + 1s);
		check(audio, packetsOf(audio, {{first, end}}));
	}
	SECTION("none")
	{
		Recording audio(in, true);
		audio.recordUntil(end + 1s);
		check(audio, packetsOf(audio, {{in, end}}));
	}
	SECTION("in another format")
	{
		Recording audio(first - 1s, true);
		audio.startRun(first, {48000, 1, 1});
		audio.recordUntil(in);
		audio.startRun(in);
		audio.recordUntil(end + 1s);
		const auto stereo = packetsOf(audio, {{in, end}});
		check(audio, stereo);
	}
}

TEST_CASE("the sound of an MP4 export ends with its last frame", "[audio]")
{
	TempDirectory dir;
	const Gops gops = makeGops(4);
	Recording audio(gops.front()->startTime() - 1s, true);
	audio.recordUntil(gops.back()->endTime() + 1s);
	const WrittenReplay written = ReplayWriter().write(captureOf(dir.path(), {audio.addedTo(sourceOf("a", gops))}));
	// A replay that goes on after its out point, which no capture leaves.
	ReplayIndex index = written.index;
	index.sources[0].out = gops[1]->packets()[1].time;
	ExportRequest request = requestFor(written, ExportFormat::Mp4);
	request.index = std::make_shared<const ReplayIndex>(index);
	std::vector<WrittenFile> files;
	ReplayExporter exporter(recording(files));
	REQUIRE(exportOnce(exporter, request).error.empty());
	REQUIRE(files.size() == 1);
	CHECK(files[0].times.size() == 7);
	const Nanoseconds start = gops.front()->startTime();
	const Nanoseconds end = gops[1]->packets()[2].time;
	checkSound(files[0], packetsOf(audio, {{start, end}}), start, end);
}

TEST_CASE("an MP4 export of a source with no sound it can hold has no sound track", "[audio]")
{
	TempDirectory dir;
	const Gops gops = makeGops(2);
	Recording odd(gops.front()->startTime());
	odd.recordUntil(gops.back()->endTime() + 1s);
	Recording early(gops.front()->startTime() - 1s, true);
	early.recordUntil(gops.front()->startTime() + 20ms);
	early.startRun(gops.back()->endTime() + 1s);
	Recording audio(gops.front()->startTime(), true);
	audio.recordUntil(gops.back()->endTime() + 1s);
	// None, one with another configuration than that of its format, and one that ends before
	// the in point.
	const WrittenReplay written = ReplayWriter().write(
		captureOf(dir.path(), {trimmed("a", gops), odd.addedTo(trimmed("b", gops)),
				       early.addedTo(trimmed("c", gops)), audio.addedTo(trimmed("d", gops))}));
	REQUIRE(written.index.sources[2].gops[0].audioSize > 0);
	std::vector<WrittenFile> files;
	ReplayExporter exporter(recording(files));
	REQUIRE(exportOnce(exporter, requestFor(written, ExportFormat::Mp4)).error.empty());
	REQUIRE(files.size() == 4);
	for (size_t i = 0; i < 3; ++i) {
		CAPTURE(i);
		CHECK_FALSE(files[i].audio);
		CHECK(files[i].sound.empty());
		CHECK(files[i].finished);
	}
	CHECK(files[3].audio == kStereo);
	CHECK_FALSE(files[3].sound.empty());
}

TEST_CASE("an MP4 export is silent where the audio is damaged, and fails if it cannot read it", "[audio]")
{
	TempDirectory dir;
	const Gops gops = makeGops(3);
	Recording audio(gops.front()->startTime() - 1s, true);
	audio.recordUntil(gops.back()->endTime() + 1s);
	const WrittenReplay written = ReplayWriter().write(captureOf(dir.path(), {audio.addedTo(sourceOf("a", gops))}));
	const fs::path segment = dir.path() / "data" / "a-000001.tpls";
	const StoredGop &second = written.index.sources[0].gops[1];
	File(segment, File::Mode::ReadWrite)
		.writeAt(tapeloop::audioOffsetOf(second) + second.audioSize - 1, std::vector<uint8_t>{0x5A});
	std::vector<WrittenFile> files;
	ReplayExporter exporter(recording(files));
	const ExportResult result = exportOnce(exporter, requestFor(written, ExportFormat::Mp4));
	REQUIRE(result.error.empty());
	REQUIRE(files.size() == 1);
	const Nanoseconds start = gops[0]->startTime();
	const Nanoseconds end = gops[2]->endTime();
	checkSound(files[0], packetsOf(audio, {{start, gops[1]->startTime()}, {gops[2]->startTime(), end}}), start,
		   end);
	CHECK(files[0].pts.size() == 3 * tapeloop::test::kGopLength);
	fs::remove(result.files.front());

	// The buffer has the pictures, and the audio cannot be read.
	fs::remove(segment);
	ExportRequest request = requestFor(written, ExportFormat::Mp4);
	request.index = std::make_shared<const ReplayIndex>(written.index);
	request.live = {{gops.begin(), gops.end()}};
	const ExportResult failed = exportOnce(exporter, request);
	CHECK(failed.error == "cannot read the audio of Camera a from " + tapeloop::utf8FromPath(dir.path()));
	CHECK(failed.files.empty());
	CHECK(namesIn(dir.path() / "Export").empty());
}

TEST_CASE("an MP4 export writes each source from its in point, in the Export folder")
{
	TempDirectory dir;
	const Gops first = makeGops(3);
	const Gops second = makeGops(2);
	const WrittenReplay written =
		ReplayWriter().write(captureOf(dir.path(), {trimmed("a", first), sourceOf("b", second)}));
	std::vector<WrittenFile> files;
	ReplayExporter exporter(recording(files));
	REQUIRE(exporter.canExport(ExportFormat::Mp4));
	const ExportResult result = exportOnce(exporter, requestFor(written, ExportFormat::Mp4));
	REQUIRE(result.error.empty());

	const fs::path folder = dir.path() / "Export";
	REQUIRE(result.files.size() == 2);
	CHECK(result.files[0] == folder / "2026-10-09 21-05-42 - Camera a.mp4");
	CHECK(result.files[1] == folder / "2026-10-09 21-05-42 - Camera b.mp4");
	CHECK(namesIn(folder) ==
	      std::vector<std::string>{"2026-10-09 21-05-42 - Camera a.mp4", "2026-10-09 21-05-42 - Camera b.mp4"});
	REQUIRE(files.size() == 2);
	CHECK(files[0].finished);
	CHECK(files[0].path.filename() == "2026-10-09 21-05-42 - Camera a.mp4.tapeloop-part");

	// The first source keeps the two frames before its in point for decoding, before
	// zero, and nothing after its out point.
	const WrittenFile &a = files[0];
	REQUIRE(a.times.size() == 14);
	const Nanoseconds in = first.front()->packets()[2].time;
	CHECK(a.times[0] == first.front()->packets()[0].time - in);
	CHECK(a.times[0] < Nanoseconds{0});
	CHECK(a.times[2] == Nanoseconds{0});
	CHECK(a.times.back() == first.back()->packets()[3].time - in);
	CHECK(a.pts.front() == first.front()->packets()[0].pts);
	const WrittenFile &b = files[1];
	CHECK(b.times.size() == 10);
	CHECK(b.times.front() == Nanoseconds{0});
}

TEST_CASE("an export that fails leaves no file, and one that is done again gets a new name")
{
	TempDirectory dir;
	const WrittenReplay written =
		ReplayWriter().write(captureOf(dir.path(), {sourceOf("a", makeGops(2)), sourceOf("b", makeGops(2))}));
	const fs::path folder = dir.path() / "Export";
	{
		// The second source fails after the first one's file is complete.
		std::vector<WrittenFile> files;
		ReplayExporter exporter(recording(files, 13));
		const ExportResult result = exportOnce(exporter, requestFor(written, ExportFormat::Mp4));
		CHECK(result.error == "no space left on the disk");
		CHECK(result.files.empty());
		CHECK(namesIn(folder).empty());
	}
	std::vector<WrittenFile> files;
	ReplayExporter exporter(recording(files));
	REQUIRE(exportOnce(exporter, requestFor(written, ExportFormat::Mp4)).error.empty());
	const ExportResult again = exportOnce(exporter, requestFor(written, ExportFormat::Mp4));
	REQUIRE(again.error.empty());
	REQUIRE(again.files.size() == 2);
	CHECK(again.files[0].filename() == "2026-10-09 21-05-42 - Camera a (2).mp4");
	CHECK(again.files[1].filename() == "2026-10-09 21-05-42 - Camera b (2).mp4");
}

TEST_CASE("an export that fails at its sound leaves no file", "[audio]")
{
	TempDirectory dir;
	const Gops gops = makeGops(2);
	Recording audio(gops.front()->startTime() - 1s, true);
	audio.recordUntil(gops.back()->endTime() + 1s);
	const WrittenReplay written = ReplayWriter().write(
		captureOf(dir.path(), {audio.addedTo(sourceOf("a", gops)), audio.addedTo(sourceOf("b", gops))}));
	std::vector<WrittenFile> whole;
	{
		ReplayExporter exporter(recording(whole));
		const ExportResult result = exportOnce(exporter, requestFor(written, ExportFormat::Mp4));
		REQUIRE(result.files.size() == 2);
		for (const fs::path &file : result.files) {
			fs::remove(file);
		}
	}
	// The first packet, one between two pictures, the last of a file, which comes after all of
	// its pictures, and one of the second file.
	const auto packets = static_cast<int>(whole[0].sound.size());
	REQUIRE(whole[0].sound.back().frames == whole[0].times.size());
	for (const int failAt : {0, packets / 2, packets - 1, packets + 2}) {
		CAPTURE(failAt);
		std::vector<WrittenFile> files;
		ReplayExporter exporter(recordingSound(files, failAt));
		const ExportResult result = exportOnce(exporter, requestFor(written, ExportFormat::Mp4));
		CHECK(result.error == "no space left on the disk");
		CHECK(result.files.empty());
		CHECK(files.size() == (failAt < packets ? 1 : 2));
		CHECK_FALSE(files.back().finished);
		CHECK(namesIn(dir.path() / "Export").empty());
	}
}

TEST_CASE("a name an export would take, or its half-written file, is passed over")
{
	TempDirectory dir;
	File(dir.path() / "x.mp4", File::Mode::CreateNew).flush();
	File(dir.path() / "x (2).mp4.tapeloop-part", File::Mode::CreateNew).flush();
	CHECK(tapeloop::freeExportPath(dir.path(), "x", ".mp4", {}) == dir.path() / "x (3).mp4");
	CHECK(tapeloop::freeExportPath(dir.path(), "x", ".mp4", {dir.path() / "x (3).mp4"}) ==
	      dir.path() / "x (4).mp4");
	CHECK(tapeloop::freeExportPath(dir.path(), "y", ".tplp", {}) == dir.path() / "y.tplp");
	CHECK(tapeloop::mp4Stem(dir.path() / "2026-10-09 21-05-42.tplp", "Cam/1") == "2026-10-09 21-05-42 - Cam_1");
}

TEST_CASE("an export whose name is taken while it is written gets the next free one")
{
	TempDirectory dir;
	const WrittenReplay written = ReplayWriter().write(captureOf(dir.path(), {sourceOf("a", makeGops(1))}));
	ReplayExporter exporter([] { return std::make_unique<NameTakingWriter>(); });
	const ExportResult result = exportOnce(exporter, requestFor(written, ExportFormat::Mp4));
	REQUIRE(result.error.empty());
	const fs::path folder = dir.path() / "Export";
	REQUIRE(result.files.size() == 1);
	CHECK(result.files.front() == folder / "2026-10-09 21-05-42 - Camera a (2).mp4");
	CHECK(tapeloop::test::fileBytes(result.files.front()) == std::vector<uint8_t>{1});
	CHECK(tapeloop::test::fileBytes(folder / "2026-10-09 21-05-42 - Camera a.mp4") == std::vector<uint8_t>{2});
	CHECK(namesIn(folder).size() == 2);
}

TEST_CASE("an MP4 export that cannot open its file leaves the file at that path")
{
	TempDirectory dir;
	const WrittenReplay written = ReplayWriter().write(captureOf(dir.path(), {sourceOf("a", makeGops(1))}));
	ReplayExporter exporter([] { return std::make_unique<TakenPathWriter>(); });
	const ExportResult result = exportOnce(exporter, requestFor(written, ExportFormat::Mp4));
	CHECK_FALSE(result.error.empty());
	CHECK(result.files.empty());
	const fs::path folder = dir.path() / "Export";
	REQUIRE(namesIn(folder) == std::vector<std::string>{"2026-10-09 21-05-42 - Camera a.mp4.tapeloop-part"});
	CHECK(tapeloop::test::fileBytes(folder / "2026-10-09 21-05-42 - Camera a.mp4.tapeloop-part") ==
	      std::vector<uint8_t>{3});
}

TEST_CASE("a self-contained export whose half-written file is another's leaves it there")
{
	TempDirectory dir;
	const WrittenReplay written = ReplayWriter().write(captureOf(dir.path(), {sourceOf("a", makeGops(1))}));
	ReplayExporter exporter;
	ExportResult result;
	{
		const tapeloop::test::ClaimHookScope hook(takePartFile);
		result = exportOnce(exporter, requestFor(written, ExportFormat::Replay));
	}
	CHECK_FALSE(result.error.empty());
	CHECK(result.files.empty());
	const fs::path folder = dir.path() / "Export";
	REQUIRE(namesIn(folder) == std::vector<std::string>{"2026-10-09 21-05-42.tplp.tapeloop-part"});
	CHECK(tapeloop::test::fileBytes(folder / "2026-10-09 21-05-42.tplp.tapeloop-part") ==
	      std::vector<uint8_t>{'t', 'h', 'e', 'i', 'r', 's'});
}

TEST_CASE("a self-contained export plays without the broadcast folder")
{
	TempDirectory dir;
	Gops first = makeGops(2);
	const Gops hevc = makeGops(2, 10, VideoCodec::Hevc, nullptr);
	first.insert(first.end(), hevc.begin(), hevc.end());
	const Gops second = makeGops(3);
	const WrittenReplay written =
		ReplayWriter().write(captureOf(dir.path(), {trimmed("a", first), sourceOf("b", second)}));
	ReplayExporter exporter;
	CHECK_FALSE(exporter.canExport(ExportFormat::Mp4));
	CHECK(exporter.canExport(ExportFormat::Replay));
	ExportRequest request = requestFor(written, ExportFormat::Replay);
	request.tags = {"goal", "Gol de visita"};
	const ExportResult result = exportOnce(exporter, request);
	REQUIRE(result.error.empty());
	REQUIRE(result.files.size() == 1);
	const fs::path exported = dir.path() / "Moved.tplp";
	CHECK(result.files.front() == dir.path() / "Export" / "2026-10-09 21-05-42.tplp");
	fs::rename(result.files.front(), exported);
	fs::remove_all(dir.path() / "data");

	const std::optional<ReplayIndex> index = tapeloop::readReplayIndex(exported);
	REQUIRE(index);
	CHECK(tapeloop::selfContained(*index));
	CHECK(index->id != written.index.id);
	REQUIRE(index->sources.size() == 2);
	CHECK(index->sources[0].in == written.index.sources[0].in);
	CHECK(index->sources[0].runs.size() == 2);
	CHECK(tapeloop::decodeTags(tapeloop::test::fileBytes(exported)) == request.tags);
	GopReader reader;
	const std::vector<const Gops *> gops = {&first, &second};
	for (size_t s = 0; s < 2; ++s) {
		REQUIRE(index->sources[s].gops.size() == gops[s]->size());
		for (size_t g = 0; g < gops[s]->size(); ++g) {
			const std::shared_ptr<const Gop> read = reader.read(exported, index->sources[s], g).gop;
			REQUIRE(read);
			CHECK(sameGop(*read, *(*gops[s])[g]));
		}
	}
}

TEST_CASE("a self-contained export is listed next to the replay it came from")
{
	TempDirectory dir;
	const WrittenReplay written =
		ReplayWriter().write(captureOf(dir.path() / "Liga A", {sourceOf("a", makeGops(2))}));
	ReplayExporter exporter;
	const ExportResult result = exportOnce(exporter, requestFor(written, ExportFormat::Replay));
	REQUIRE(result.error.empty());
	fs::create_directories(dir.path() / "Liga B");
	fs::copy_file(result.files.front(), dir.path() / "Liga B" / "Imported.tplp");

	const tapeloop::ReplayScan scan = tapeloop::scanReplays(dir.path());
	REQUIRE(scan.replays.size() == 2);
	CHECK(scan.replays[0].intact);
	CHECK(scan.replays[1].intact);
	CHECK(scan.replays[0].id != scan.replays[1].id);
	tapeloop::ReplayLibrary library;
	CHECK(library.addFound(scan.replays[0]) != 0);
	CHECK(library.addFound(scan.replays[1]) != 0);
	CHECK(library.size() == 2);
}

TEST_CASE("an export reads the buffers' own GOPs while they last")
{
	TempDirectory dir;
	const Gops gops = makeGops(2);
	const WrittenReplay written = ReplayWriter().write(captureOf(dir.path(), {sourceOf("a", gops)}));
	fs::remove_all(dir.path() / "data");
	ExportRequest request = requestFor(written, ExportFormat::Replay);
	request.index = std::make_shared<const ReplayIndex>(written.index);
	ReplayExporter exporter;
	// Without the segments, the GOPs the buffer let go of cannot be read.
	CHECK_FALSE(exportOnce(exporter, request).error.empty());
	request.live = {{gops[0], gops[1]}};
	const ExportResult result = exportOnce(exporter, request);
	REQUIRE(result.error.empty());
	CHECK(tapeloop::readReplayIndex(result.files.front()));
}

TEST_CASE("a self-contained export has the audio stored with each GOP, whole", "[audio]")
{
	TempDirectory dir;
	// The second GOP has the audio of the gap after it.
	Gops gops = makeGops(2);
	const Gops after = makeGops(4, 30);
	gops.insert(gops.end(), after.begin(), after.end());
	Recording audio(gops[1]->startTime() + 1ms);
	audio.recordUntil(gops.back()->endTime() + 1s);
	ReplayWriter writer;
	const auto cut = [&](size_t to) {
		return audio.addedTo({"a", "Camera a", Clip(gops, gops[0]->startTime(), gops[to]->packets()[1].time)});
	};
	// The next capture shares its GOPs, so what it has for the last one goes on after its clip.
	writer.write(captureOf(dir.path(), {cut(5)}));
	const WrittenReplay written = writer.write(captureOf(dir.path(), {cut(3), sourceOf("b", makeGops(2))}));
	const std::vector<uint8_t> segment = tapeloop::test::fileBytes(dir.path() / "data" / "a-000001.tpls");
	const Clip clip = cut(3).clip;

	ReplayExporter exporter;
	const ExportResult result = exportOnce(exporter, requestFor(written, ExportFormat::Replay));
	REQUIRE(result.error.empty());
	fs::remove_all(dir.path() / "data");
	const fs::path &exported = result.files.front();
	const std::vector<uint8_t> copy = tapeloop::test::fileBytes(exported);
	const std::optional<ReplayIndex> index = tapeloop::readReplayIndex(exported);
	REQUIRE(index);
	REQUIRE(index->sources.size() == 2);
	for (size_t g = 0; g < 4; ++g) {
		CAPTURE(g);
		const StoredGop &from = written.index.sources[0].gops[g];
		const StoredGop &to = index->sources[0].gops[g];
		CHECK((from.audioSize > 0) == (g > 0));
		REQUIRE(to.audioSize == from.audioSize);
		if (to.audioSize == 0) {
			CHECK(to.audioHeaderCrc == 0);
			continue;
		}
		const auto chunkIn = [&](const std::vector<uint8_t> &bytes, const StoredGop &gop) {
			return std::span(bytes).subspan(static_cast<size_t>(tapeloop::audioOffsetOf(gop)),
							gop.audioSize);
		};
		const auto was = chunkIn(segment, from);
		const auto is = chunkIn(copy, to);
		CHECK(std::ranges::equal(is.subspan(tapeloop::kChunkHeaderSize),
					 was.subspan(tapeloop::kChunkHeaderSize)));
		// Its number means nothing here, as with the other chunks.
		CHECK(std::ranges::all_of(is.subspan(20, 4), [](uint8_t byte) { return byte == 0; }));
	}
	CHECK(index->sources[1].gops[0].audioSize == 0);

	tapeloop::StoredGops played(exported, index->sources[0], {});
	const tapeloop::AudioRead read = played.readAudio(clip.startTime(), clip.endTime());
	CHECK_FALSE(read.damaged);
	CHECK_FALSE(read.slice.empty());
	CHECK(sameAudio(read.slice, tapeloop::sliceAudio(clip.audio(), clip.startTime(), clip.endTime())));
	for (size_t g = 0; g < 4; ++g) {
		CHECK(played.read(g));
	}
}

TEST_CASE("a self-contained export leaves out audio that is damaged, and fails if it cannot read it", "[audio]")
{
	TempDirectory dir;
	const Gops gops = makeGops(3);
	Recording audio(gops.front()->startTime());
	audio.recordUntil(gops.back()->endTime() + 1s);
	const WrittenReplay written = ReplayWriter().write(captureOf(dir.path(), {audio.addedTo(sourceOf("a", gops))}));
	const fs::path segment = dir.path() / "data" / "a-000001.tpls";
	const StoredGop &second = written.index.sources[0].gops[1];
	File(segment, File::Mode::ReadWrite)
		.writeAt(tapeloop::audioOffsetOf(second) + second.audioSize - 1, std::vector<uint8_t>{0x5A});
	ReplayExporter exporter;
	const ExportResult result = exportOnce(exporter, requestFor(written, ExportFormat::Replay));
	REQUIRE(result.error.empty());
	const std::optional<ReplayIndex> index = tapeloop::readReplayIndex(result.files.front());
	REQUIRE(index);
	GopReader reader;
	for (size_t g = 0; g < 3; ++g) {
		CAPTURE(g);
		const tapeloop::StoredAudio read = reader.readAudio(result.files.front(), index->sources[0], g);
		CHECK_FALSE(read.failure);
		CHECK((read.blocks != nullptr) == (g != 1));
		CHECK(reader.read(result.files.front(), index->sources[0], g));
	}
	fs::remove(result.files.front());

	// The buffer has the pictures, and the audio cannot be read.
	fs::remove(segment);
	ExportRequest request = requestFor(written, ExportFormat::Replay);
	request.index = std::make_shared<const ReplayIndex>(written.index);
	request.live = {{gops.begin(), gops.end()}};
	const ExportResult failed = exportOnce(exporter, request);
	CHECK(failed.error == "cannot read the audio of Camera a from " + tapeloop::utf8FromPath(dir.path()));
	CHECK(failed.files.empty());
	CHECK(namesIn(dir.path() / "Export").empty());
}

TEST_CASE("an export refuses a replay that lists one GOP for two sources")
{
	TempDirectory dir;
	const WrittenReplay written = ReplayWriter().write(captureOf(dir.path(), {sourceOf("a", makeGops(2))}));
	// Its source twice under one key: the copy would hold each GOP twice.
	ReplayIndex index = written.index;
	index.sources.push_back(index.sources.front());
	fs::remove(written.manifest);
	File(written.manifest, File::Mode::CreateNew).writeAt(0, tapeloop::encodeManifest(index, {}));
	ReplayExporter exporter;
	const ExportResult result = exportOnce(exporter, requestFor(written, ExportFormat::Replay));
	CHECK_FALSE(result.error.empty());
	CHECK(result.files.empty());
	CHECK_FALSE(fs::exists(dir.path() / "Export"));
}

TEST_CASE("an MP4 export refuses a GOP whose times are not the ones its index gives")
{
	TempDirectory dir;
	const Gops gops = makeGops(1);
	const WrittenReplay written = ReplayWriter().write(captureOf(dir.path(), {sourceOf("a", gops)}));
	// A self-contained file whose CRCs all hold, with its frames near the end of time in
	// its index and near the start in its GOP: farther apart than a count can hold.
	const Gop &original = *gops.front();
	tapeloop::GopBuilder builder(original.frameDuration());
	builder.setCodecConfig(original.codec(), tapeloop::test::h264Config());
	ReplayIndex index = written.index;
	StoredSource &source = index.sources.front();
	for (size_t i = 0; i < original.packets().size(); ++i) {
		const tapeloop::PacketRecord &packet = original.packets()[i];
		const Nanoseconds step = original.frameDuration() * static_cast<int64_t>(i);
		builder.append({original.packetData(i), packet.pts, packet.dts,
				Nanoseconds{-6'000'000'000'000'000'000} + step, packet.keyframe});
		source.frameTimes[i] = Nanoseconds{4'000'000'000'000'000'000} + step;
	}
	source.in = source.frameTimes.front();
	source.out = source.frameTimes.back();
	const std::shared_ptr<const Gop> crafted = builder.seal();
	ExportRequest request = requestFor(written, ExportFormat::Replay);
	request.index = std::make_shared<const ReplayIndex>(index);
	request.live = {{crafted}};
	std::vector<WrittenFile> files;
	ReplayExporter exporter(recording(files));
	const ExportResult copy = exportOnce(exporter, request);
	REQUIRE(copy.error.empty());
	REQUIRE(tapeloop::readReplayIndex(copy.files.front()));

	ExportRequest mp4;
	mp4.format = ExportFormat::Mp4;
	mp4.manifest = copy.files.front();
	CHECK_FALSE(exportOnce(exporter, mp4).error.empty());
	CHECK(files.empty());
	CHECK(namesIn(dir.path() / "Export" / "Export").empty());
}

TEST_CASE("an export's progress never goes past its end")
{
	TempDirectory dir;
	const Gops gops = makeGops(2);
	const WrittenReplay written = ReplayWriter().write(captureOf(dir.path(), {sourceOf("a", gops)}));
	// A first GOP from the buffers that holds all ten frames the index counts, so that
	// the export writes more packets than it counted.
	tapeloop::test::SyntheticEncoder::Config settings;
	settings.gopLength = 2 * tapeloop::test::kGopLength;
	tapeloop::test::SyntheticEncoder encoder(settings);
	tapeloop::GopBuilder builder(encoder.frameDuration());
	builder.setCodecConfig(VideoCodec::H264, tapeloop::test::h264Config());
	for (int64_t frame = 0; frame < settings.gopLength; ++frame) {
		builder.append(encoder.next());
	}
	const std::shared_ptr<const Gop> whole = builder.seal();
	ExportRequest request = requestFor(written, ExportFormat::Mp4);
	request.live = {{whole, gops[1]}};

	std::vector<WrittenFile> files;
	Pause pause(12);
	ReplayExporter exporter(recording(files, -1, &pause));
	const uint64_t ticket = exporter.exportReplay(request);
	pause.waitUntilReached();
	const std::optional<tapeloop::ExportProgress> progress = exporter.progress();
	pause.release();
	exporter.waitUntilIdle();
	REQUIRE(progress);
	CHECK(progress->ticket == ticket);
	CHECK(progress->packets == 10);
	CHECK(progress->packetsDone == 10);
	REQUIRE(exporter.poll().size() == 1);
	REQUIRE(files.size() == 1);
	CHECK(files.front().times.size() == 15);
}

TEST_CASE("an export's progress is at its end while the last of its sound is written", "[audio]")
{
	TempDirectory dir;
	const Gops gops = makeGops(2);
	Recording audio(gops.front()->startTime() - 1s, true);
	audio.recordUntil(gops.back()->endTime() + 1s);
	const WrittenReplay written = ReplayWriter().write(captureOf(dir.path(), {audio.addedTo(sourceOf("a", gops))}));
	std::vector<WrittenFile> files;
	{
		ReplayExporter exporter(recording(files));
		REQUIRE(exportOnce(exporter, requestFor(written, ExportFormat::Mp4)).error.empty());
	}
	REQUIRE(files.size() == 1);
	REQUIRE(files[0].sound.back().frames == 10);
	Pause pause(static_cast<int>(files[0].sound.size()) - 1);
	ReplayExporter exporter(recordingSound(files, -1, &pause));
	exporter.exportReplay(requestFor(written, ExportFormat::Mp4));
	pause.waitUntilReached();
	const std::optional<tapeloop::ExportProgress> progress = exporter.progress();
	const size_t pending = exporter.pending();
	pause.release();
	exporter.waitUntilIdle();
	REQUIRE(progress);
	CHECK(progress->packetsDone == 10);
	CHECK(progress->packets == 10);
	CHECK(pending == 1);
	CHECK_FALSE(exporter.progress());
	REQUIRE(exporter.poll().size() == 1);
}

TEST_CASE("an export's progress counts each picture once, and none of its sound", "[audio]")
{
	const int written = GENERATE(1, 4, 7);
	CAPTURE(written);
	TempDirectory dir;
	const Gops gops = makeGops(2);
	Recording audio(gops.front()->startTime() - 1s, true);
	audio.recordUntil(gops.back()->endTime() + 1s);
	const WrittenReplay replay = ReplayWriter().write(captureOf(dir.path(), {audio.addedTo(sourceOf("a", gops))}));
	std::vector<WrittenFile> files;
	Pause pause(written);
	ReplayExporter exporter(recording(files, -1, &pause));
	exporter.exportReplay(requestFor(replay, ExportFormat::Mp4));
	pause.waitUntilReached();
	const std::optional<tapeloop::ExportProgress> progress = exporter.progress();
	pause.release();
	exporter.waitUntilIdle();
	REQUIRE(progress);
	CHECK(progress->packetsDone == static_cast<uint64_t>(written));
	CHECK(progress->packets == 10);
	REQUIRE(files.size() == 1);
	REQUIRE_FALSE(files[0].sound.empty());
	// Some of the sound was written by then.
	CHECK(files[0].sound.front().frames < static_cast<size_t>(written));
}

TEST_CASE("an exporter keeps no GOP once its exports are done")
{
	TempDirectory dir;
	const WrittenReplay written = ReplayWriter().write(captureOf(dir.path(), {sourceOf("a", makeGops(2))}));
	std::optional<ReplayIndex> read = tapeloop::readReplayIndex(written.manifest);
	REQUIRE(read);
	const auto index = std::make_shared<const ReplayIndex>(std::move(*read));
	// Each GOP read from a segment holds the configuration of its run.
	const std::shared_ptr<const tapeloop::CodecConfig> &config = index->sources.front().runs.front().config;
	REQUIRE(config);
	REQUIRE(config.use_count() == 1);
	std::vector<WrittenFile> files;
	ReplayExporter exporter(recording(files));
	for (const ExportFormat format : {ExportFormat::Mp4, ExportFormat::Replay}) {
		ExportRequest request = requestFor(written, format);
		request.index = index;
		REQUIRE(exportOnce(exporter, request).error.empty());
		CHECK(config.use_count() == 1);
	}
}

TEST_CASE("a scan leaves alone the file an export is writing")
{
	TempDirectory dir;
	const fs::path folder = dir.path() / "Liga 2026-10-09 21-00";
	const WrittenReplay written = ReplayWriter().write(captureOf(folder, {sourceOf("a", makeGops(2))}));
	std::vector<WrittenFile> files;
	Pause pause(0);
	ReplayExporter exporter(recording(files, -1, &pause));
	exporter.exportReplay(requestFor(written, ExportFormat::Mp4));
	pause.waitUntilReached();
	const bool writing = fs::exists(folder / "Export" / "2026-10-09 21-05-42 - Camera a.mp4.tapeloop-part");
	const tapeloop::ReplayScan scan = tapeloop::scanReplays(dir.path());
	pause.release();
	exporter.waitUntilIdle();
	CHECK(writing);
	CHECK(scan.removed.empty());
	const std::vector<ExportResult> results = exporter.poll();
	REQUIRE(results.size() == 1);
	CHECK(results.front().error.empty());
	CHECK(namesIn(folder / "Export") == std::vector<std::string>{"2026-10-09 21-05-42 - Camera a.mp4"});
}

TEST_CASE("an exporter that goes during an export stops it and leaves no file")
{
	TempDirectory dir;
	const WrittenReplay written = ReplayWriter().write(captureOf(dir.path(), {sourceOf("a", makeGops(20))}));
	std::vector<WrittenFile> files;
	Pause pause(0);
	auto exporter = std::make_unique<ReplayExporter>(recording(files, -1, &pause, -1, kStoppedGopTime));
	exporter->exportReplay(requestFor(written, ExportFormat::Mp4));
	pause.waitUntilReached();
	pause.release();
	exporter.reset();
	REQUIRE(files.size() == 1);
	CHECK(files.front().times.size() < static_cast<size_t>(20 * tapeloop::test::kGopLength));
	CHECK_FALSE(files.front().finished);
	CHECK(namesIn(dir.path() / "Export").empty());
}

TEST_CASE("a stopped exporter reports the export it stopped, and drops the others")
{
	TempDirectory dir;
	const WrittenReplay written = ReplayWriter().write(captureOf(dir.path(), {sourceOf("a", makeGops(20))}));
	std::vector<WrittenFile> files;
	Pause pause(0);
	ReplayExporter exporter(recording(files, -1, &pause, -1, kStoppedGopTime));
	const uint64_t running = exporter.exportReplay(requestFor(written, ExportFormat::Mp4));
	exporter.exportReplay(requestFor(written, ExportFormat::Replay));
	pause.waitUntilReached();
	pause.release();
	exporter.stop();
	const std::vector<ExportResult> results = exporter.poll();
	REQUIRE(results.size() == 1);
	CHECK(results.front().ticket == running);
	CHECK(results.front().error == "stopped, OBS is closing");
	CHECK(results.front().files.empty());
	// One asked for later is dropped too, rather than waited for.
	exporter.exportReplay(requestFor(written, ExportFormat::Replay));
	CHECK(exporter.pending() == 0);
	exporter.waitUntilIdle();
	CHECK(exporter.poll().empty());
	CHECK(namesIn(dir.path() / "Export").empty());
	exporter.stop();
}

TEST_CASE("an export stops at the next GOP while it writes the sound", "[audio]")
{
	TempDirectory dir;
	const Gops gops = makeGops(4);
	Recording audio(gops.front()->startTime() - 1s, true);
	audio.recordUntil(gops.back()->endTime() + 1s);
	const WrittenReplay written = ReplayWriter().write(captureOf(dir.path(), {audio.addedTo(sourceOf("a", gops))}));
	std::vector<WrittenFile> files;
	Pause pause(1);
	ReplayExporter exporter(recordingSound(files, -1, &pause));
	const ExportRequest request = requestFor(written, ExportFormat::Mp4);
	exporter.exportReplay(request);
	pause.waitUntilReached();
	stopHeld(exporter, pause, request);
	const std::vector<ExportResult> results = exporter.poll();
	REQUIRE(results.size() == 1);
	CHECK(results.front().error == "stopped, OBS is closing");
	CHECK(results.front().files.empty());
	REQUIRE(files.size() == 1);
	CHECK(files.front().times.size() == static_cast<size_t>(tapeloop::test::kGopLength));
	CHECK(namesIn(dir.path() / "Export").empty());
}

TEST_CASE("an export stops while it looks for the format of the sound", "[audio]")
{
	TempDirectory dir;
	const Gops first = makeGops(1);
	const Gops second = makeGops(3);
	Recording audio(second.front()->startTime() - 1s, true);
	audio.recordUntil(second.back()->endTime() + 1s);
	const WrittenReplay written = ReplayWriter().write(
		captureOf(dir.path(), {sourceOf("a", first), audio.addedTo(sourceOf("b", second))}));
	ExportRequest request = requestFor(written, ExportFormat::Mp4);
	request.index = std::make_shared<const ReplayIndex>(written.index);
	request.live = {{first.begin(), first.end()}, {second.begin(), second.end()}};
	// So that looking at any of its audio is another error.
	fs::remove(dir.path() / "data" / "b-000001.tpls");

	// Held at the last picture of the first source, before the search in the second.
	std::vector<WrittenFile> files;
	Pause pause(static_cast<int>(tapeloop::test::kGopLength) - 1);
	ReplayExporter exporter(recording(files, -1, &pause));
	exporter.exportReplay(request);
	pause.waitUntilReached();
	stopHeld(exporter, pause, request);
	const std::vector<ExportResult> results = exporter.poll();
	REQUIRE(results.size() == 1);
	CHECK(results.front().error == "stopped, OBS is closing");
	CHECK(results.front().files.empty());
	CHECK(files.size() == 1);
	CHECK(namesIn(dir.path() / "Export").empty());
}

TEST_CASE("an export finds the audio of a GOP without going over those before it", "[audio]")
{
	TempDirectory dir;
	const Gops gops = makeGops(1000);
	Recording audio(gops.front()->startTime() - 1s, true);
	audio.recordUntil(gops.back()->endTime() + 1s);
	const WrittenReplay written = ReplayWriter().write(captureOf(dir.path(), {audio.addedTo(sourceOf("a", gops))}));
	std::vector<WrittenFile> files;
	ReplayExporter exporter(recording(files));
	for (const ExportFormat format : {ExportFormat::Mp4, ExportFormat::Replay}) {
		CAPTURE(static_cast<int>(format));
		const size_t before = tapeloop::audioPlacesLookedAt();
		REQUIRE(exportOnce(exporter, requestFor(written, format)).error.empty());
		// Enough to find and add each GOP in the reader's cache, where going over those before it
		// would take 500 on average.
		CHECK(tapeloop::audioPlacesLookedAt() - before <= 100 * gops.size());
	}
}

#ifndef _WIN32

TEST_CASE("an export whose folder cannot be flushed once it has its name is done")
{
	TempDirectory dir;
	const WrittenReplay written = ReplayWriter().write(captureOf(dir.path(), {sourceOf("a", makeGops(2))}));
	std::vector<WrittenFile> files;
	ReplayExporter exporter(recording(files));
	const tapeloop::test::ClaimHookScope hook(failDirectoryFlush);
	for (const ExportFormat format : {ExportFormat::Mp4, ExportFormat::Replay}) {
		CAPTURE(static_cast<int>(format));
		const ExportResult result = exportOnce(exporter, requestFor(written, format));
		CHECK(result.error.empty());
		REQUIRE(result.files.size() == 1);
		CHECK(fs::exists(result.files.front()));
	}
	CHECK(namesIn(tapeloop::exportFolderOf(written.manifest)).size() == 2);
}

#endif

TEST_CASE("an export that runs out of memory is reported and leaves no file")
{
	if (!tapeloop::test::kAllocationFailures) {
		SKIP("allocation failures cannot be injected in this configuration");
	}
	for (const ExportFormat format : {ExportFormat::Mp4, ExportFormat::Replay}) {
		TempDirectory dir;
		const Gops gops = makeGops(2);
		Recording audio(gops.front()->startTime(), true);
		audio.recordUntil(gops.back()->endTime() + 1s);
		const WrittenReplay written =
			ReplayWriter().write(captureOf(dir.path(), {audio.addedTo(sourceOf("a", gops))}));
		// Not before, since the replay's own files are made on this thread.
		const tapeloop::test::ClaimHookScope hook(failOnceCreated);
		// Fails in turn each allocation the export thread makes once its file exists,
		// until an export gets by without reaching the one that would fail. An export that
		// only had no memory to cache a GOP it read is done all the same.
		std::optional<uintmax_t> size;
		bool failed = true;
		for (size_t skip = 0; failed; ++skip) {
			CAPTURE(format, skip);
			REQUIRE(skip < 5000);
			memoryFailure.skip = skip;
			std::vector<WrittenFile> files;
			uint64_t ticket = 0;
			std::vector<ExportResult> results;
			{
				ReplayExporter exporter(recording(files));
				ticket = exporter.exportReplay(requestFor(written, format));
				exporter.waitUntilIdle();
				results = exporter.poll();
			}
			REQUIRE(memoryFailure.failure);
			failed = memoryFailure.failure->triggered();
			// Only now, since the thread it was made on uses it until it ends.
			memoryFailure.failure.reset();
			REQUIRE(results.size() == 1);
			const ExportResult &result = results.front();
			CHECK(result.ticket == ticket);
			const bool done = result.error.empty();
			CHECK((done || failed));
			CHECK(result.files.size() == (done ? 1 : 0));
			CHECK(namesIn(dir.path() / "Export").size() == (done ? 1 : 0));
			// The recorded MP4 is one byte long whatever it holds, so its size says nothing.
			// That of a replay is the same with all its audio, and not without.
			if (done && format == ExportFormat::Mp4) {
				REQUIRE(files.size() == 1);
				CHECK(files.front().finished);
				CHECK(files.front().pts.size() == 2 * tapeloop::test::kGopLength);
				const Nanoseconds start = gops.front()->startTime();
				const Nanoseconds end = gops.back()->endTime();
				checkSound(files.front(), packetsOf(audio, {{start, end}}), start, end);
			}
			if (skip == 0) {
				CHECK_FALSE(done);
			}
			for (const fs::path &file : result.files) {
				CHECK(fs::file_size(file) == size.value_or(fs::file_size(file)));
				size = fs::file_size(file);
				fs::remove(file);
			}
		}
	}
}

TEST_CASE("a poll that runs out of memory leaves the finished exports to the next")
{
	if (!tapeloop::test::kAllocationFailures) {
		SKIP("allocation failures cannot be injected in this configuration");
	}
	TempDirectory dir;
	const WrittenReplay written = ReplayWriter().write(captureOf(dir.path(), {sourceOf("a", makeGops(1))}));
	ReplayExporter exporter;
	const uint64_t first = exporter.exportReplay(requestFor(written, ExportFormat::Replay));
	const uint64_t second = exporter.exportReplay(requestFor(written, ExportFormat::Replay));
	exporter.waitUntilIdle();
	// Fails in turn each allocation of a poll, until one gets by without reaching the one
	// that would fail.
	std::vector<ExportResult> results;
	bool failed = true;
	for (size_t skip = 0; failed; ++skip) {
		CAPTURE(skip);
		REQUIRE(skip < 100);
		bool threw = false;
		{
			const tapeloop::test::AllocationFailure failure(skip);
			try {
				results = exporter.poll();
			} catch (const std::bad_alloc &) {
				threw = true;
			}
			failed = failure.triggered();
		}
		CHECK(threw == failed);
	}
	// A result moved out by a poll that failed would still be there, but empty.
	REQUIRE(results.size() == 2);
	CHECK(results[0].ticket == first);
	CHECK(results[0].files.size() == 1);
	CHECK(results[1].ticket == second);
	CHECK(results[1].files.size() == 1);
	CHECK(exporter.poll().empty());
}

TEST_CASE("an MP4 export without an MP4 writer fails, and so does one of a replay that is gone")
{
	TempDirectory dir;
	const WrittenReplay written = ReplayWriter().write(captureOf(dir.path(), {sourceOf("a", makeGops(1))}));
	ReplayExporter exporter;
	CHECK(exportOnce(exporter, requestFor(written, ExportFormat::Mp4)).error == "MP4 export is not available here");
	ExportRequest gone = requestFor(written, ExportFormat::Replay);
	gone.manifest = dir.path() / "missing.tplp";
	CHECK_FALSE(exportOnce(exporter, gone).error.empty());
}
