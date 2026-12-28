// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

// The replay storage as a whole: what a crash or a damaged file leaves readable, and what
// a capture costs.

#include "core/FileIo.hpp"
#include "core/GopReader.hpp"
#include "core/ReplayNames.hpp"
#include "core/ReplayWriter.hpp"
#include "core/SourceBuffer.hpp"

#include "AllocationCounter.hpp"
#include "AudioRecording.hpp"
#include "StoredReplays.hpp"
#include "SyntheticEncoder.hpp"
#include "TempDirectory.hpp"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <limits>
#include <map>
#include <optional>
#include <random>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#ifndef _WIN32
#include <csignal>
#include <fcntl.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

using tapeloop::CaptureSource;
using tapeloop::Clip;
using tapeloop::EncodedPacket;
using tapeloop::FileStep;
using tapeloop::GopReader;
using tapeloop::Nanoseconds;
using tapeloop::ReplayCapture;
using tapeloop::ReplayIndex;
using tapeloop::ReplayWriter;
using tapeloop::ReplayWriterConfig;
using tapeloop::SourceBuffer;
using tapeloop::StoredSource;
using tapeloop::test::captureOf;
using tapeloop::test::Gops;
using tapeloop::test::slice;
using tapeloop::test::SyntheticEncoder;
using tapeloop::test::TempDirectory;

namespace fs = std::filesystem;
using namespace std::chrono_literals;

namespace {

constexpr size_t kNoLimit = std::numeric_limits<size_t>::max();

// GOPs of thirty frames at 60 fps, from one encoder run.
Gops encode(size_t count, size_t keyframeSize, size_t frameSize)
{
	SyntheticEncoder::Config settings;
	settings.gopLength = 30;
	settings.keyframeSize = keyframeSize;
	settings.frameSize = frameSize;
	SyntheticEncoder encoder(settings);
	tapeloop::GopBuilder builder(encoder.frameDuration());
	builder.setCodecConfig(tapeloop::VideoCodec::H264, tapeloop::test::h264Config());
	Gops gops;
	for (size_t gop = 0; gop < count; ++gop) {
		for (int frame = 0; frame < 30; ++frame) {
			builder.append(encoder.next());
		}
		gops.push_back(builder.seal());
	}
	return gops;
}

ReplayCapture captureOfSources(const fs::path &folder, const Gops &gops, size_t sources, const std::string &stem)
{
	std::vector<CaptureSource> captured;
	for (size_t source = 0; source < sources; ++source) {
		captured.push_back(tapeloop::test::sourceOf("source-" + std::to_string(source), gops));
	}
	return captureOf(folder, std::move(captured), stem);
}

Gops heldGops(const SourceBuffer &buffer)
{
	const Clip all = buffer.clip(Nanoseconds::min(), Nanoseconds::max());
	return {all.gops().begin(), all.gops().end()};
}

// Every GOP of the replay reads back whole, with the bytes the encoder gave it.
bool readsBackWhole(const fs::path &manifest)
{
	const std::optional<ReplayIndex> index = tapeloop::readReplayIndex(manifest);
	if (!index) {
		return false;
	}
	GopReader reader(0);
	for (const StoredSource &source : index->sources) {
		for (size_t gop = 0; gop < source.gops.size(); ++gop) {
			const auto read = reader.read(manifest, source, gop).gop;
			if (!read || !tapeloop::test::hasExpectedBytes(*read)) {
				return false;
			}
		}
	}
	return true;
}

#ifndef _WIN32
// Waits for the child to report one more capture. False once it is gone, however it ended.
bool nextReport(int reports)
{
	unsigned char done = 0;
	ssize_t got = 0;
	do {
		got = ::read(reports, &done, 1);
	} while (got < 0 && errno == EINTR);
	return got == 1;
}

// Kills this process at the first write that would take a file past this size, with the
// bytes up to it written.
void dieAtFileSize(uint64_t size)
{
	const rlimit limit{static_cast<rlim_t>(size), static_cast<rlim_t>(size)};
	const auto die = [](int) {
		::kill(::getpid(), SIGKILL);
	};
	if (std::signal(SIGXFSZ, die) == SIG_ERR || ::setrlimit(RLIMIT_FSIZE, &limit) != 0) {
		::_exit(4);
	}
}

// The last two GOPs of the replay's first source are in different segments.
bool endsAcrossSegments(const fs::path &manifest)
{
	const std::optional<ReplayIndex> index = tapeloop::readReplayIndex(manifest);
	if (!index || index->sources.empty() || index->sources.front().gops.size() < 2) {
		return false;
	}
	const auto &gops = index->sources.front().gops;
	return gops[gops.size() - 2].segment != gops.back().segment;
}

// What each capture takes: three sources over a window of ten GOPs that moves two at a time,
// with the audio there was by then. The encoder still held the end of the last GOP's.
std::vector<std::vector<CaptureSource>> sourcesWithAudio(const Gops &gops)
{
	tapeloop::test::Recording audio(gops.front()->startTime());
	std::vector<std::vector<CaptureSource>> captures;
	for (size_t first = 0; first + 10 <= gops.size(); first += 2) {
		const Gops window = slice(gops, first, first + 10);
		audio.recordUntil(window.back()->endTime());
		std::vector<CaptureSource> &sources = captures.emplace_back();
		for (size_t source = 0; source < 3; ++source) {
			sources.push_back(
				audio.addedTo(tapeloop::test::sourceOf("source-" + std::to_string(source), window)));
		}
	}
	return captures;
}

tapeloop::AudioSlice soundOf(const Clip &clip)
{
	return tapeloop::sliceAudio(clip.audio(), clip.startTime(), clip.endTime());
}

// Every GOP reads back whole, and so does all the sound its capture had.
bool readsBackWithSound(const fs::path &manifest, const std::vector<CaptureSource> &sources)
{
	const std::optional<ReplayIndex> index = tapeloop::readReplayIndex(manifest);
	if (!index || index->sources.size() != sources.size()) {
		return false;
	}
	for (size_t i = 0; i < sources.size(); ++i) {
		const Clip &clip = sources[i].clip;
		tapeloop::StoredGops stored(manifest, index->sources[i], {});
		const tapeloop::AudioRead read = stored.readAudio(clip.startTime(), clip.endTime());
		if (read.unavailable || read.damaged || !tapeloop::test::sameAudio(read.slice, soundOf(clip))) {
			return false;
		}
	}
	return readsBackWhole(manifest);
}

// The first source's last GOP in one replay is in another place in the next, which has two
// more after it.
bool storesLastGopAgain(const fs::path &manifest, const fs::path &next)
{
	const std::optional<ReplayIndex> before = tapeloop::readReplayIndex(manifest);
	const std::optional<ReplayIndex> after = tapeloop::readReplayIndex(next);
	if (!before || !after) {
		return false;
	}
	const tapeloop::StoredGop &old = before->sources.at(0).gops.at(9);
	const tapeloop::StoredGop &again = after->sources.at(0).gops.at(7);
	return old.segment != again.segment || old.offset != again.offset;
}

// Sizes at which the first segment of the first source ends right before the audio of a GOP,
// and inside it, for each GOP the second and the third capture store there. A writer puts
// the same captures in the same places every time.
std::vector<uint64_t> sizesAtAudio(const std::vector<std::vector<CaptureSource>> &captures,
				   const ReplayWriterConfig &config, std::mt19937 &random)
{
	TempDirectory dir;
	ReplayWriter writer(config);
	const auto write = [&](size_t i) {
		return writer.write(captureOf(dir.path(), captures[i], "replay " + std::to_string(i)));
	};
	const tapeloop::WrittenReplay first = write(0);
	const StoredSource &source = first.index.sources.front();
	const uint32_t segment = source.gops.front().segment;
	const fs::path path = tapeloop::segmentPath(first.manifest, source, segment);
	std::vector<uint64_t> sizes;
	for (size_t i = 1; i <= 2; ++i) {
		const uint64_t before = fs::file_size(path);
		const tapeloop::WrittenReplay written = write(i);
		for (const tapeloop::StoredGop &gop : written.index.sources.front().gops) {
			if (gop.segment == segment && gop.offset >= before) {
				const uint64_t audio = tapeloop::audioOffsetOf(gop);
				sizes.push_back(audio);
				sizes.push_back(audio + 1 + random() % (gop.audioSize - 1));
			}
		}
	}
	return sizes;
}
#endif

} // namespace

#ifndef _WIN32
TEST_CASE("a writer killed at any point leaves every replay it finished whole")
{
	// Each capture appends some GOPs with their audio and finds the others on disk, except
	// the last of the capture before, stored again now that it has all of its audio. The
	// parent kills the child at a random moment and reads back every replay the child had
	// reported.
	//
	// The parent waits for the child to report some captures and then for a share of the
	// time a capture took, so that the moment of the kill follows the speed of the machine.
	// The seed fixes both numbers of each round. It does not fix the instruction the kill
	// lands on, which still depends on timing.
	//
	// Few of those kills land in the audio, so the child ends the last rounds itself, once a
	// segment has reached a size chosen for that.
	if (tapeloop::test::kThreadSanitizer) {
		SKIP("a crash of the writer is no data race, and the thread sanitizer can fail after a fork");
	}
	// Small GOPs, since under ASan reading replays back takes most of the test's time. A
	// segment takes fifteen with their audio. The first capture stores ten and the others
	// three each, so the third ends one segment and starts the next.
	const Gops gops = encode(200, 2500, 560);
	const std::vector<std::vector<CaptureSource>> captures = sourcesWithAudio(gops);
	for (const std::vector<CaptureSource> &sources : captures) {
		REQUIRE_FALSE(soundOf(sources.front().clip).packets.empty());
	}
	// The last one is for the writer that comes after the crash.
	const size_t kCaptures = captures.size() - 1;
	constexpr size_t kRandomRounds = 30;
	const uint32_t seed = std::random_device{}();
	CAPTURE(seed);
	std::mt19937 random(seed);
	ReplayWriterConfig config;
	config.segmentBytes = size_t{552} << 10;
	config.writeBytes = size_t{64} << 10;
	const std::vector<uint64_t> chosenSizes = sizesAtAudio(captures, config, random);
	REQUIRE(chosenSizes.size() == 2 * 5);
	const size_t rounds = kRandomRounds + chosenSizes.size();
	// The first capture creates the folder and writes all of its GOPs, so it takes longer.
	std::chrono::steady_clock::duration firstTook{};
	std::chrono::steady_clock::duration laterTook{};
	size_t cutRounds = 0;
	size_t cutAtAudio = 0;
	bool capturedAcrossSegments = false;
	bool storedAgain = false;
	for (size_t round = 0; round < rounds; ++round) {
		const uint64_t chosenSize = round < kRandomRounds ? 0 : chosenSizes[round - kRandomRounds];
		// One round in ten is aimed at its first capture, and one round goes deeper than
		// the others, past more changes of segment.
		size_t waitFor = 1 + random() % 4;
		auto permille = static_cast<int>(random() % 1000);
		if (chosenSize != 0) {
			waitFor = kCaptures;
			permille = 0;
		} else if (round % 10 == 9) {
			waitFor = 0;
		} else if (round == kRandomRounds / 2) {
			waitFor = 16 + random() % 8;
		}
		CAPTURE(round, waitFor, permille, chosenSize);
		TempDirectory dir;
		const fs::path folder = dir.path() / "Liga 2026-10-09 21-00";
		const auto replayPath = [&folder](size_t i) {
			return folder / ("replay " + std::to_string(i) + ".tplp");
		};
		int finished[2] = {-1, -1};
		REQUIRE(::pipe(finished) == 0);
		auto last = std::chrono::steady_clock::now();
		const pid_t child = ::fork();
		REQUIRE(child >= 0);
		if (child == 0) {
			::close(finished[0]);
			if (chosenSize != 0) {
				dieAtFileSize(chosenSize);
			}
			try {
				ReplayWriter writer(config);
				for (size_t i = 0; i < kCaptures; ++i) {
					writer.write(captureOf(folder, captures[i], "replay " + std::to_string(i)));
					const auto done = static_cast<unsigned char>(i);
					if (::write(finished[1], &done, 1) != 1) {
						::_exit(3);
					}
				}
			} catch (...) {
				::_exit(2);
			}
			::_exit(0);
		}
		::close(finished[1]);
		size_t reported = 0;
		while (reported < waitFor && nextReport(finished[0])) {
			const auto now = std::chrono::steady_clock::now();
			(reported == 0 ? firstTook : laterTook) = now - last;
			last = now;
			++reported;
		}
		std::this_thread::sleep_for((waitFor == 0 ? firstTook : laterTook) * permille / 1000);
		::kill(child, SIGKILL);
		int status = 0;
		pid_t reaped = 0;
		do {
			reaped = ::waitpid(child, &status, 0);
		} while (reaped < 0 && errno == EINTR);
		REQUIRE(reaped == child);
		// Any other signal is a crash of the writer itself.
		const bool killed = WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL;
		REQUIRE((killed || (WIFEXITED(status) && WEXITSTATUS(status) == 0)));
		while (nextReport(finished[0])) {
			++reported;
		}
		::close(finished[0]);
		if (chosenSize != 0) {
			const fs::path segment = folder / "data" / tapeloop::segmentFileName("source-0", 1);
			if (killed && fs::file_size(segment) == chosenSize) {
				++cutAtAudio;
			}
		} else if (killed && reported > 0 && reported < kCaptures) {
			++cutRounds;
		}

		for (size_t i = 0; i < reported; ++i) {
			CAPTURE(i);
			const fs::path manifest = replayPath(i);
			CHECK(readsBackWithSound(manifest, captures[i]));
			// Every capture but the first appends three GOPs to each source.
			capturedAcrossSegments = capturedAcrossSegments || (i > 0 && endsAcrossSegments(manifest));
			storedAgain = storedAgain || (i > 0 && storesLastGopAgain(replayPath(i - 1), manifest));
		}
		// What the crash left is a half written manifest at most, and every manifest there
		// is whole, the one the child had not reported yet included. The scan only looks
		// for the segments, so that one is read back too.
		const fs::path unreported = replayPath(reported);
		if (fs::exists(unreported)) {
			CHECK(readsBackWithSound(unreported, captures[reported]));
		}
		const tapeloop::ReplayScan scan = tapeloop::scanReplays(dir.path());
		CHECK(scan.removed.size() <= 1);
		CHECK(scan.errors.empty());
		CHECK(scan.replays.size() >= reported);
		CHECK(scan.replays.size() <= reported + 1);
		for (const tapeloop::FoundReplay &found : scan.replays) {
			CHECK(found.intact);
		}
		// OBS starting again writes on next to what the crash left.
		ReplayWriter after(config);
		const tapeloop::WrittenReplay next = after.write(captureOf(folder, captures.back(), "after"));
		CHECK(readsBackWithSound(next.manifest, captures.back()));
		for (size_t i = 0; i < reported; ++i) {
			CHECK(readsBackWithSound(replayPath(i), captures[i]));
		}
	}
	// A round that ends with nothing reported, or with everything, says little about a crash.
	CHECK(cutRounds > kRandomRounds / 2);
	CHECK(cutAtAudio == chosenSizes.size());
	CHECK(capturedAcrossSegments);
	CHECK(storedAgain);
}
#endif

TEST_CASE("a segment cut short loses only the GOPs past the cut")
{
	const Gops gops = encode(40, 20000, 4000);
	const uint32_t seed = std::random_device{}();
	CAPTURE(seed);
	std::mt19937 random(seed);
	ReplayWriterConfig config;
	config.segmentBytes = size_t{1} << 20;
	for (int round = 0; round < 30; ++round) {
		CAPTURE(round);
		TempDirectory dir;
		ReplayWriter writer(config);
		std::vector<fs::path> manifests;
		for (size_t i = 0; i < 4; ++i) {
			manifests.push_back(writer.write(captureOfSources(dir.path(), slice(gops, 8 * i, 8 * i + 16), 2,
									  std::to_string(i)))
						    .manifest);
		}
		std::vector<fs::path> segments;
		for (const auto &entry : fs::directory_iterator(dir.path() / "data")) {
			segments.push_back(entry.path());
		}
		std::sort(segments.begin(), segments.end());
		const fs::path cut = segments[random() % segments.size()];
		const uint64_t at = random() % (fs::file_size(cut) + 1);
		CAPTURE(tapeloop::utf8FromPath(cut.filename()), at);
		fs::resize_file(cut, at);

		for (const fs::path &manifest : manifests) {
			const std::optional<ReplayIndex> index = tapeloop::readReplayIndex(manifest);
			REQUIRE(index);
			GopReader reader(0);
			for (const StoredSource &source : index->sources) {
				for (size_t gop = 0; gop < source.gops.size(); ++gop) {
					const tapeloop::StoredGop &stored = source.gops[gop];
					const bool lost = tapeloop::segmentPath(manifest, source, stored.segment) ==
								  cut &&
							  stored.offset + stored.size > at;
					const auto read = reader.read(manifest, source, gop).gop;
					CHECK(static_cast<bool>(read) != lost);
					if (read) {
						CHECK(tapeloop::test::hasExpectedBytes(*read));
					}
				}
			}
		}
	}
}

TEST_CASE("a manifest cut short anywhere is listed as damaged")
{
	const Gops gops = encode(6, 20000, 4000);
	TempDirectory dir;
	ReplayWriter writer;
	const fs::path kept = writer.write(captureOfSources(dir.path() / "Liga", gops, 2, "kept")).manifest;
	const fs::path cut = writer.write(captureOfSources(dir.path() / "Liga", gops, 2, "cut")).manifest;
	const uint64_t size = fs::file_size(cut);
	const std::vector<uint8_t> whole = tapeloop::test::fileBytes(cut);
	const uint32_t seed = std::random_device{}();
	CAPTURE(seed);
	std::mt19937 random(seed);
	for (int round = 0; round < 50; ++round) {
		const uint64_t at = random() % size;
		CAPTURE(at);
		fs::resize_file(cut, at);
		const tapeloop::ReplayScan scan = tapeloop::scanReplays(dir.path());
		REQUIRE(scan.replays.size() == 2);
		CHECK_FALSE(scan.replays[0].intact);
		CHECK(scan.replays[1].manifest == kept);
		CHECK(scan.replays[1].intact);
		tapeloop::File(cut, tapeloop::File::Mode::ReadWrite).writeAt(0, whole);
	}
}

namespace {

constexpr size_t kNoStep = std::numeric_limits<size_t>::max();

// The kind of a step and its size, which is 0 for a flush.
using DiskStep = std::pair<FileStep, size_t>;

std::vector<DiskStep> diskSteps;
size_t failingStep = kNoStep;
std::errc failingWith{};

std::system_error diskError(std::errc error)
{
	return {std::make_error_code(error), "the disk refused"};
}

void takeDiskStep(FileStep kind, uint64_t, size_t size)
{
	diskSteps.emplace_back(kind, size);
	if (diskSteps.size() - 1 == failingStep) {
		throw diskError(failingWith);
	}
}

// Records into diskSteps every write and flush of a File while it lives. The one numbered
// failing, from 0, fails with the error, and only that one, so that a failure nobody
// noticed is not covered up by the next.
class DiskSteps {
public:
	explicit DiskSteps(size_t failing = kNoStep, std::errc error = {})
	{
		diskSteps.clear();
		failingStep = failing;
		failingWith = error;
		tapeloop::setFileHook(takeDiskStep);
	}
	~DiskSteps() { tapeloop::setFileHook(nullptr); }
	DiskSteps(const DiskSteps &) = delete;
	DiskSteps &operator=(const DiskSteps &) = delete;
};

std::vector<DiskStep> sortedDiskSteps()
{
	std::vector<DiskStep> steps = diskSteps;
	std::sort(steps.begin(), steps.end());
	return steps;
}

// The GOPs of the capture the tests make fail.
constexpr size_t kNextFrom = 6;
constexpr size_t kNextCount = 12;

ReplayWriterConfig smallSegments()
{
	ReplayWriterConfig config;
	config.segmentBytes = size_t{40} << 10;
	config.writeBytes = size_t{8} << 10;
	return config;
}

// A broadcast of two sources with two replays. The capture the tests make fail comes
// next: it finds some of its GOPs on disk, appends others to the segments left open, and
// goes on in new ones.
class Broadcast {
public:
	Broadcast()
	{
		capture(0, 6);
		capture(3, 9);
	}

	tapeloop::WrittenReplay capture(size_t from, size_t to)
	{
		tapeloop::WrittenReplay written = writer_.write(
			captureOfSources(folder_, slice(gops_, from, to), 2, "replay " + std::to_string(from)));
		replays_.push_back(written.manifest);
		return written;
	}

	tapeloop::WrittenReplay captureNext() { return capture(kNextFrom, kNextFrom + kNextCount); }

	void checkNextFails(FileStep kind, size_t step, std::errc error)
	{
		const std::vector<std::string> names = namesInFolder();
		const std::map<fs::path, uint64_t> sizes = segmentSizes();
		std::optional<std::system_error> failure;
		{
			const DiskSteps disk(step, error);
			try {
				captureNext();
			} catch (const std::system_error &e) {
				failure = e;
			}
		}
		REQUIRE(failure);
		CHECK(diskSteps.at(step).first == kind);
		CHECK(failure->code() == error);
		CHECK(std::string(failure->what()) == diskError(error).what());
		CHECK(namesInFolder() == names);

		// What the capture wrote before it failed may never reach the disk. Dropping it
		// shows a later replay that still counts on it.
		for (const auto &[path, size] : segmentSizes()) {
			const auto before = sizes.find(path);
			fs::resize_file(path, before != sizes.end() ? before->second : 0);
		}
		checkReplays();
	}

	// The same writer takes the capture that failed again, and one that shares GOPs with it.
	// The first takes the steps of a new writer, so nothing of the failed one is left in it:
	// no file still to be flushed, no GOPs still to be written.
	void checkWritesAgain(const std::vector<DiskStep> &stepsOfNew)
	{
		for (const size_t from : {kNextFrom, kNextFrom + 4}) {
			CAPTURE(from);
			const DiskSteps disk;
			const tapeloop::WrittenReplay written = capture(from, from + kNextCount);
			if (from == kNextFrom) {
				CHECK(sortedDiskSteps() == stepsOfNew);
			}
			REQUIRE(written.index.sources.size() == 2);
			for (const StoredSource &source : written.index.sources) {
				tapeloop::test::requireReadsBack(written.manifest, source,
								 slice(gops_, from, from + kNextCount));
			}
		}
		checkReplays();
	}

private:
	// The replays written are there, whole, and nothing else is.
	void checkReplays() const
	{
		const tapeloop::ReplayScan scan = tapeloop::scanReplays(dir_.path());
		CHECK(scan.removed.empty());
		CHECK(scan.errors.empty());
		CHECK(scan.replays.size() == replays_.size());
		for (const tapeloop::FoundReplay &found : scan.replays) {
			CHECK(found.intact);
		}
		for (const fs::path &manifest : replays_) {
			CAPTURE(tapeloop::utf8FromPath(manifest.filename()));
			CHECK(readsBackWhole(manifest));
		}
	}

	std::vector<std::string> namesInFolder() const
	{
		std::vector<std::string> names;
		for (const auto &entry : fs::directory_iterator(folder_)) {
			names.push_back(tapeloop::utf8FromPath(entry.path().filename()));
		}
		std::sort(names.begin(), names.end());
		return names;
	}

	std::map<fs::path, uint64_t> segmentSizes() const
	{
		std::map<fs::path, uint64_t> sizes;
		for (const auto &entry : fs::directory_iterator(folder_ / "data")) {
			// Asked of the file itself: a directory can list an old size for one still open.
			sizes.emplace(entry.path(),
				      tapeloop::File(entry.path(), tapeloop::File::Mode::ReadOnly).size());
		}
		return sizes;
	}

	TempDirectory dir_;
	fs::path folder_ = dir_.path() / "Liga 2026-10-09 21-00";
	Gops gops_ = tapeloop::test::makeGops(kNextFrom + kNextCount + 4);
	ReplayWriter writer_{smallSegments()};
	std::vector<fs::path> replays_;
};

// The numbers of the writes and of the flushes in the capture the tests make fail.
struct CaptureSteps {
	std::vector<size_t> writes;
	std::vector<size_t> flushes;
};

CaptureSteps stepsOfNextCapture()
{
	Broadcast broadcast;
	const DiskSteps disk;
	const tapeloop::WrittenReplay written = broadcast.captureNext();
	REQUIRE(written.gopsShared > 0);
	REQUIRE(written.gopsAppended > 0);
	CaptureSteps steps;
	for (size_t i = 0; i < diskSteps.size(); ++i) {
		(diskSteps[i].first == FileStep::Write ? steps.writes : steps.flushes).push_back(i);
	}
	return steps;
}

// The steps a new writer takes for the same capture, sorted.
std::vector<DiskStep> stepsOfNewWriter()
{
	TempDirectory dir;
	const Gops gops = tapeloop::test::makeGops(kNextFrom + kNextCount);
	ReplayWriter writer(smallSegments());
	const DiskSteps disk;
	writer.write(captureOfSources(dir.path(), slice(gops, kNextFrom, kNextFrom + kNextCount), 2, "replay"));
	return sortedDiskSteps();
}

} // namespace

TEST_CASE("a capture whose segment cannot be flushed fails, says why, and leaves earlier replays whole")
{
	// Each source rolls over at least once, and the manifest is flushed last.
	const std::vector<size_t> flushes = stepsOfNextCapture().flushes;
	REQUIRE(flushes.size() >= 5);
	const std::vector<DiskStep> stepsOfNew = stepsOfNewWriter();
	for (const size_t flush : flushes) {
		CAPTURE(flush);
		Broadcast broadcast;
		broadcast.checkNextFails(FileStep::Flush, flush, std::errc::io_error);
		broadcast.checkWritesAgain(stepsOfNew);
	}
}

TEST_CASE("a disk that fills during a capture fails that capture, and the next one writes once there is room")
{
	// More writes than a header and one of GOPs for each file, so some disk fills in the
	// middle of a segment's GOPs.
	const CaptureSteps steps = stepsOfNextCapture();
	REQUIRE(steps.writes.size() > 2 * steps.flushes.size());
	const std::vector<DiskStep> stepsOfNew = stepsOfNewWriter();
	for (const size_t write : steps.writes) {
		CAPTURE(write);
		Broadcast broadcast;
		broadcast.checkNextFails(FileStep::Write, write, std::errc::no_space_on_device);
		// Still full: not even the first write of the next one fits.
		broadcast.checkNextFails(FileStep::Write, 0, std::errc::no_space_on_device);
		broadcast.checkWritesAgain(stepsOfNew);
	}
}

TEST_CASE("packets a replay on disk could not give back never enter a buffer")
{
	// Two GOPs of an encoder that shows each frame twenty ticks after its dts.
	SyntheticEncoder encoder({.gopLength = 5});
	SourceBuffer buffer({.window = 1h, .maxBytes = kNoLimit, .frameDuration = encoder.frameDuration()});
	for (int frame = 0; frame < 10; ++frame) {
		EncodedPacket packet = encoder.next();
		packet.pts += 20;
		buffer.push(packet);
	}
	CHECK(buffer.stats().gopCount == 0);
	CHECK(buffer.stats().droppedBeforeKeyframe == 10);

	// The same delay in the middle of a run ends the run there.
	for (int frame = 10; frame < 20; ++frame) {
		EncodedPacket packet = encoder.next();
		packet.pts += frame == 17 ? 20 : 0;
		buffer.push(packet);
	}
	CHECK(buffer.stats().discontinuities == 1);
	CHECK(buffer.stats().droppedBeforeKeyframe == 13);
	const Gops held = heldGops(buffer);
	REQUIRE(held.size() == 2);
	CHECK(held.back()->packets().size() == 2);

	TempDirectory dir;
	const fs::path manifest =
		ReplayWriter().write(captureOf(dir.path(), {tapeloop::test::sourceOf("a", held)})).manifest;
	const std::optional<ReplayIndex> index = tapeloop::readReplayIndex(manifest);
	REQUIRE(index);
	tapeloop::test::requireReadsBack(manifest, index->sources.front(), held);
}

TEST_CASE("whatever a buffer keeps reads back from disk GOP for GOP")
{
	const uint32_t seed = std::random_device{}();
	CAPTURE(seed);
	std::mt19937 random(seed);
	const auto below = [&random](uint32_t limit) {
		return static_cast<int64_t>(random() % limit);
	};
	constexpr int64_t kLargest = std::numeric_limits<int64_t>::max();
	constexpr int64_t kSmallest = std::numeric_limits<int64_t>::min();
	for (int round = 0; round < 20; ++round) {
		CAPTURE(round);
		SyntheticEncoder encoder({.gopLength = 5, .keyframeSize = 300, .frameSize = 70});
		SourceBuffer buffer({.window = 1h, .maxBytes = kNoLimit, .frameDuration = encoder.frameDuration()});
		buffer.setCodecConfig(tapeloop::VideoCodec::H264, *tapeloop::test::h264Config());
		const int64_t origin = below(2) == 0 ? 0 : -100;
		for (int frame = 0; frame < 300; ++frame) {
			EncodedPacket packet = encoder.next();
			packet.dts += origin;
			packet.pts = packet.dts + below(17);
			// One packet in twelve comes with a timing of any kind.
			switch (below(48)) {
			case 0:
				packet.pts = packet.dts + 15 + below(5);
				break;
			case 1:
				packet.pts = packet.dts - below(3);
				break;
			case 2:
				packet.pts = below(2) == 0 ? kLargest : kSmallest;
				break;
			case 3:
				packet.pts = static_cast<int64_t>(uint64_t{random()} << 32 | random());
				break;
			default:
				break;
			}
			buffer.push(packet);
		}
		const Gops held = heldGops(buffer);
		REQUIRE(held.size() > 10);

		TempDirectory dir;
		const fs::path manifest =
			ReplayWriter().write(captureOf(dir.path(), {tapeloop::test::sourceOf("a", held)})).manifest;
		const std::optional<ReplayIndex> index = tapeloop::readReplayIndex(manifest);
		REQUIRE(index);
		tapeloop::test::requireReadsBack(manifest, index->sources.front(), held);
	}
}

// Writes 8 sources of 60 s at about 30 Mbps, as a capture of a full buffer does, then a
// capture 20 s later and one of the same window again, and reads GOPs back. Not run by
// default: it writes about 2.5 GB. Run on the machine to measure with
// tapeloop-core-tests "[.measure]", with TMPDIR on the disk to measure.
TEST_CASE("replay storage costs", "[.measure]")
{
	// Keyframes of 230 KB and frames of 55 KB, 29 Mbps at 60 fps.
	const Gops gops = encode(160, 230000, 55000);
	TempDirectory dir;
	const fs::path folder = dir.path() / "Liga 2026-10-09 21-00";
	ReplayWriter writer;
	const auto timed = [&](const Gops &window, const char *what) {
		const auto start = std::chrono::steady_clock::now();
		const tapeloop::WrittenReplay written = writer.write(captureOfSources(folder, window, 8, what));
		const std::chrono::duration<double> took = std::chrono::steady_clock::now() - start;
		std::printf("%-28s %8.1f MB written, %4zu GOPs new, %4zu on disk, %6.2f s\n", what,
			    static_cast<double>(written.bytesAppended) / 1e6, written.gopsAppended, written.gopsShared,
			    took.count());
		return written;
	};
	timed(slice(gops, 0, 120), "first capture, 8 x 60 s");
	timed(slice(gops, 40, 160), "20 s later");
	const tapeloop::WrittenReplay again = timed(slice(gops, 40, 160), "the same window again");

	// The manifests of a long broadcast, listed at load.
	for (int i = 0; i < 97; ++i) {
		writer.write(captureOfSources(folder, slice(gops, 40, 160), 8, "listed " + std::to_string(i)));
	}
	auto start = std::chrono::steady_clock::now();
	const tapeloop::ReplayScan scan = tapeloop::scanReplays(dir.path());
	std::chrono::duration<double> took = std::chrono::steady_clock::now() - start;
	std::printf("scan of %zu replays %25.3f s\n", scan.replays.size(), took.count());

	const ReplayIndex &index = again.index;
	std::mt19937 random(7);
	for (const char *what : {"cold", "warm"}) {
		double total = 0;
		constexpr int kReads = 40;
		for (int i = 0; i < kReads; ++i) {
			const StoredSource &source = index.sources[random() % index.sources.size()];
			const size_t gop = random() % source.gops.size();
#ifdef __linux__
			// Elsewhere the page cache stays, and "cold" reads it warm.
			if (std::string(what) == "cold") {
				const fs::path segment =
					tapeloop::segmentPath(again.manifest, source, source.gops[gop].segment);
				const int fd = ::open(segment.c_str(), O_RDONLY);
				::posix_fadvise(fd, 0, 0, POSIX_FADV_DONTNEED);
				::close(fd);
			}
#endif
			GopReader fresh(0);
			start = std::chrono::steady_clock::now();
			const auto read = fresh.read(again.manifest, source, gop).gop;
			took = std::chrono::steady_clock::now() - start;
			REQUIRE(read);
			total += took.count();
		}
		std::printf("random GOP read, %s %18.2f ms\n", what, total / kReads * 1000);
	}
	CHECK(scan.replays.size() == 100);
}
