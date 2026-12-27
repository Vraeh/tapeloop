// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "core/ReplayWriter.hpp"

#include "core/BufferSettings.hpp"
#include "core/FileIo.hpp"
#include "core/ReplayNames.hpp"

#include "AllocationCounter.hpp"
#include "ClaimHookScope.hpp"
#include "FifoWatchdog.hpp"
#include "LeaseHolder.hpp"
#include "StoredReplays.hpp"
#include "SyntheticEncoder.hpp"
#include "TempDirectory.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <initializer_list>
#include <limits>
#include <memory>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#ifndef _WIN32
#include <unistd.h>
#endif

using tapeloop::CaptureSource;
using tapeloop::Clip;
using tapeloop::File;
using tapeloop::FileStep;
using tapeloop::GopBuilder;
using tapeloop::kMaxBufferLength;
using tapeloop::ReplayCapture;
using tapeloop::ReplayIndex;
using tapeloop::ReplayWriter;
using tapeloop::ReplayWriterConfig;
using tapeloop::SegmentFile;
using tapeloop::StoredSource;
using tapeloop::VideoCodec;
using tapeloop::WrittenReplay;
using tapeloop::test::captureOf;
using tapeloop::test::fileBytes;
using tapeloop::test::ClaimHookScope;
using tapeloop::test::Gops;
using tapeloop::test::h264Config;
using tapeloop::test::kGopLength;
using tapeloop::test::makeGops;
using tapeloop::test::readManifest;
using tapeloop::test::requireReadsBack;
using tapeloop::test::segmentsOf;
using tapeloop::test::slice;
using tapeloop::test::sourceOf;
using tapeloop::test::SyntheticEncoder;
using tapeloop::test::TempDirectory;

namespace fs = std::filesystem;
using namespace std::chrono_literals;

namespace {

// What the file hook does. It stands for another writer in the folder, which links the
// name raced to nothing right before this writer creates it (atCreate) or publishes to it,
// once. Creating files, exclusive renames, links and removing the old name of a linked file
// fail with the errors set, 0 letting them run, and flushing the folder unflushed fails
// with flushError.
struct HookPlan {
	fs::path raced{};
	bool atCreate = false;
	int createError = 0;
	int renameError = 0;
	int linkError = 0;
	int unlinkError = 0;
	fs::path unflushed{};
	int flushError = EIO;
};

HookPlan plan;

int planHook(std::string_view call, const fs::path &path) noexcept
{
	if (!plan.raced.empty() && path == plan.raced && (call == "create") == plan.atCreate) {
		std::error_code error;
		fs::create_symlink(path.parent_path() / "nothing", path, error);
		plan.raced.clear();
	}
	if (call == "create") {
		return plan.createError;
	}
	if (call == "exclusive rename") {
		return plan.renameError;
	}
	if (call == "unlink") {
		return plan.unlinkError;
	}
	if (call == "directory flush") {
		return path == plan.unflushed ? plan.flushError : 0;
	}
	return call == "link" ? plan.linkError : 0;
}

// Skips the test where links cannot be made, as on Windows without the privilege.
void requireLinks(const fs::path &dir)
{
	std::error_code error;
	fs::create_symlink(dir / "nothing", dir / "probe", error);
	if (error) {
		SKIP("links cannot be made here: " << error.message());
	}
	fs::remove(dir / "probe");
}

} // namespace

TEST_CASE("a capture is written as segments and a manifest")
{
	TempDirectory dir;
	const fs::path folder = dir.path() / "Liga 2026-10-09 21-00";
	const Gops a = makeGops(4);
	const Gops b = makeGops(3, 100, VideoCodec::Hevc, nullptr);
	ReplayCapture capture = captureOf(folder, {sourceOf("a", a), sourceOf("b", b)});
	capture.tags = {"Goal"};

	ReplayWriter writer;
	const WrittenReplay written = writer.write(capture);
	CHECK(written.manifest == folder / "2026-10-09 21-05-42.tplp");
	CHECK(written.gopsAppended == 7);
	CHECK(written.gopsShared == 0);
	CHECK(segmentsOf(folder) == std::vector<std::string>{"a-000001.tpls", "b-000001.tpls"});
	CHECK(written.bytesAppended ==
	      fs::file_size(folder / "data" / "a-000001.tpls") + fs::file_size(folder / "data" / "b-000001.tpls"));
	CHECK_FALSE(fs::exists(folder / "2026-10-09 21-05-42.tplp.part"));

	const std::optional<ReplayIndex> index = readManifest(written.manifest);
	REQUIRE(index);
	CHECK(index->id == capture.id);
	CHECK(index->capturedAtUtc == capture.capturedAtUtc);
	CHECK(index->start == capture.start);
	CHECK(index->end == capture.end);
	REQUIRE(index->sources.size() == 2);
	CHECK(index->sources[0].key == "a");
	CHECK(index->sources[0].name == "Camera a");
	CHECK(index->sources[1].runs.front().codec == VideoCodec::Hevc);
	CHECK(index->sources[1].runs.front().config == nullptr);
	CHECK(index->sources[0].frameTimes.size() == 4 * kGopLength);
	CHECK(index->sources[0].in == a.front()->startTime());
	CHECK(index->sources[0].out == a.back()->lastTime());
	requireReadsBack(written.manifest, index->sources[0], a);
	requireReadsBack(written.manifest, index->sources[1], b);
	CHECK(tapeloop::decodeTags(fileBytes(written.manifest)) == std::vector<std::string>{"Goal"});
}

TEST_CASE("a capture's index before writing has everything but the places of its GOPs")
{
	TempDirectory dir;
	ReplayCapture capture = captureOf(dir.path(), {sourceOf("a", makeGops(3)), sourceOf("b", makeGops(2, 40))});
	capture.sources.push_back({"empty", "Empty", Clip()});
	const ReplayIndex pending = tapeloop::indexOf(capture);
	const WrittenReplay written = ReplayWriter().write(capture);
	CHECK(pending.id == written.index.id);
	CHECK(pending.start == written.index.start);
	CHECK(pending.capturedAtClock == written.index.capturedAtClock);
	REQUIRE(pending.sources.size() == 2);
	for (size_t s = 0; s < pending.sources.size(); ++s) {
		const StoredSource &before = pending.sources[s];
		const StoredSource &after = written.index.sources[s];
		CHECK(before.key == after.key);
		CHECK(before.name == after.name);
		CHECK(before.in == after.in);
		CHECK(before.out == after.out);
		CHECK(before.frameTimes == after.frameTimes);
		REQUIRE(before.runs.size() == after.runs.size());
		REQUIRE(before.gops.size() == after.gops.size());
		for (size_t g = 0; g < before.gops.size(); ++g) {
			CHECK(before.gops[g].packetCount == after.gops[g].packetCount);
			CHECK(before.gops[g].run == after.gops[g].run);
			CHECK(before.gops[g].size == 0);
			CHECK(after.gops[g].size > 0);
		}
	}
}

TEST_CASE("a replay's index is read back from its manifest")
{
	TempDirectory dir;
	const WrittenReplay written = ReplayWriter().write(captureOf(dir.path(), {sourceOf("a", makeGops(2))}));
	const std::optional<ReplayIndex> index = tapeloop::readReplayIndex(written.manifest);
	REQUIRE(index);
	CHECK(index->id == written.index.id);
	CHECK(index->sources[0].frameTimes == written.index.sources[0].frameTimes);
	CHECK_FALSE(tapeloop::readReplayIndex(dir.path() / "missing.tplp"));
	fs::resize_file(written.manifest, 100);
	CHECK_FALSE(tapeloop::readReplayIndex(written.manifest));
}

TEST_CASE("a GOP already written is stored once")
{
	TempDirectory dir;
	const Gops gops = makeGops(15);
	ReplayWriter writer;
	const WrittenReplay first = writer.write(captureOf(dir.path(), {sourceOf("a", slice(gops, 0, 10))}, "one"));
	const uint64_t afterFirst = fs::file_size(dir.path() / "data" / "a-000001.tpls");
	const WrittenReplay second = writer.write(captureOf(dir.path(), {sourceOf("a", slice(gops, 5, 15))}, "two"));
	CHECK(second.gopsShared == 5);
	CHECK(second.gopsAppended == 5);
	CHECK(second.bytesAppended == fs::file_size(dir.path() / "data" / "a-000001.tpls") - afterFirst);
	CHECK(second.bytesAppended < first.bytesAppended);

	const std::optional<ReplayIndex> one = readManifest(first.manifest);
	const std::optional<ReplayIndex> two = readManifest(second.manifest);
	REQUIRE(one);
	REQUIRE(two);
	for (size_t i = 0; i < 5; ++i) {
		CHECK(two->sources[0].gops[i].offset == one->sources[0].gops[i + 5].offset);
	}
	requireReadsBack(first.manifest, one->sources[0], slice(gops, 0, 10));
	requireReadsBack(second.manifest, two->sources[0], slice(gops, 5, 15));

	// Nothing new at all: only the manifest is written.
	const WrittenReplay again = writer.write(captureOf(dir.path(), {sourceOf("a", slice(gops, 3, 12))}, "three"));
	CHECK(again.gopsAppended == 0);
	CHECK(again.bytesAppended == 0);
}

TEST_CASE("a GOP captured while it was still growing is written again once complete")
{
	TempDirectory dir;
	SyntheticEncoder::Config settings;
	settings.gopLength = kGopLength;
	SyntheticEncoder encoder(settings);
	GopBuilder builder(encoder.frameDuration());
	builder.setCodecConfig(VideoCodec::H264, h264Config());
	for (int frame = 0; frame < 3; ++frame) {
		builder.append(encoder.next());
	}
	const Gops partial{builder.snapshot()};
	for (int frame = 3; frame < kGopLength; ++frame) {
		builder.append(encoder.next());
	}
	const Gops complete{builder.seal()};

	ReplayWriter writer;
	writer.write(captureOf(dir.path(), {sourceOf("a", partial)}, "one"));
	const WrittenReplay second = writer.write(captureOf(dir.path(), {sourceOf("a", complete)}, "two"));
	CHECK(second.gopsAppended == 1);
	const std::optional<ReplayIndex> index = readManifest(second.manifest);
	REQUIRE(index);
	requireReadsBack(second.manifest, index->sources[0], complete);
}

namespace {

// GOPs of the synthetic encoder from a time on, in whole seconds of its clock.
Gops gopsAt(std::chrono::seconds time, size_t count)
{
	constexpr int64_t kFramesPerSecond = 60;
	return makeGops(count, time.count() * kFramesPerSecond);
}

} // namespace

TEST_CASE("a writer forgets the GOPs no buffer can hold any more")
{
	TempDirectory dir;
	ReplayWriter writer;
	// b is captured only once, so nothing but the captures of a can let go of its GOPs.
	writer.write(captureOf(dir.path(), {sourceOf("a", gopsAt(0s, 10)), sourceOf("b", gopsAt(0s, 10))}));
	CHECK(writer.knownGops() == 20);

	// Four captures lie within the longest buffer of the newest one, itself included.
	for (int capture = 1; capture <= 20; ++capture) {
		CAPTURE(capture);
		writer.write(captureOf(dir.path(), {sourceOf("a", gopsAt(capture * 100s, 10))}));
		CHECK(writer.knownGops() <= 50);
	}
	CHECK(writer.knownGops() == 40);
}

TEST_CASE("a GOP a buffer can still hold is shared whatever was captured since")
{
	TempDirectory dir;
	const Gops first = gopsAt(1000s, 3);
	ReplayWriter writer;
	writer.write(captureOf(dir.path(), {sourceOf("a", first)}));

	SECTION("another source was captured a whole buffer later")
	{
		const Gops later =
			gopsAt(1000s + std::chrono::duration_cast<std::chrono::seconds>(kMaxBufferLength), 3);
		writer.write(captureOf(dir.path(), {sourceOf("b", later)}));
	}

	SECTION("the clock went back, or a capture from before was written after")
	{
		writer.write(captureOf(dir.path(), {sourceOf("a", gopsAt(0s, 3))}));
	}

	SECTION("the sources of a capture start at different times")
	{
		const Gops newer = gopsAt(1200s, 3);
		writer.write(captureOf(dir.path(), {sourceOf("b", newer), sourceOf("c", gopsAt(1500s, 3))}));
	}

	const WrittenReplay again = writer.write(captureOf(dir.path(), {sourceOf("a", first)}));
	CHECK(again.gopsShared == 3);
	CHECK(again.gopsAppended == 0);
	const std::optional<ReplayIndex> index = readManifest(again.manifest);
	REQUIRE(index);
	requireReadsBack(again.manifest, index->sources[0], first);
}

TEST_CASE("segments roll over at their bound and each decodes on its own")
{
	TempDirectory dir;
	const Gops first = makeGops(6);
	const Gops second = makeGops(6, 30, VideoCodec::Hevc, nullptr);
	Gops gops = first;
	gops.insert(gops.end(), second.begin(), second.end());
	const uint64_t chunk = tapeloop::gopChunkSize(*gops.front());
	ReplayWriterConfig config;
	// The header, a RUN chunk and three GOP chunks.
	config.segmentBytes = tapeloop::kReplayAlignment + tapeloop::runChunkSize(*gops.front()) + 3 * chunk;
	config.writeBytes = 1;
	ReplayWriter writer(config);
	const WrittenReplay written = writer.write(captureOf(dir.path(), {sourceOf("a", gops)}));
	CHECK(segmentsOf(dir.path()) ==
	      std::vector<std::string>{"a-000001.tpls", "a-000002.tpls", "a-000003.tpls", "a-000004.tpls"});
	for (const std::string &segment : segmentsOf(dir.path())) {
		CHECK(fs::file_size(dir.path() / "data" / segment) <= config.segmentBytes);
	}

	const std::optional<ReplayIndex> index = readManifest(written.manifest);
	REQUIRE(index);
	const StoredSource &source = index->sources[0];
	std::vector<uint32_t> segments;
	for (const tapeloop::StoredGop &gop : source.gops) {
		segments.push_back(gop.segment);
	}
	CHECK(segments == std::vector<uint32_t>{1, 1, 1, 2, 2, 2, 3, 3, 3, 4, 4, 4});
	CHECK(source.runs.size() == 2);
	requireReadsBack(written.manifest, source, gops);
	// A segment that starts in the middle of a run still names the run first.
	for (const std::string &segment : segmentsOf(dir.path())) {
		const std::vector<uint8_t> bytes = fileBytes(dir.path() / "data" / segment);
		const auto header = tapeloop::decodeSegmentHeader(bytes);
		REQUIRE(header);
		CHECK(header->sourceKey == "a");
		CHECK(header->sourceName == "Camera a");
		CHECK_FALSE(tapeloop::peekGopKey(std::span<const uint8_t>(bytes).subspan(tapeloop::kReplayAlignment)));
	}
}

TEST_CASE("a GOP larger than a segment gets one of its own")
{
	TempDirectory dir;
	const Gops gops = makeGops(3);
	ReplayWriterConfig config;
	config.segmentBytes = tapeloop::kReplayAlignment;
	ReplayWriter writer(config);
	const WrittenReplay written = writer.write(captureOf(dir.path(), {sourceOf("a", gops)}));
	CHECK(segmentsOf(dir.path()).size() == 3);
	const std::optional<ReplayIndex> index = readManifest(written.manifest);
	REQUIRE(index);
	requireReadsBack(written.manifest, index->sources[0], gops);
}

TEST_CASE("a replay whose name is taken gets a number")
{
	TempDirectory dir;
	const Gops gops = makeGops(2);
	ReplayWriter writer;
	CHECK(writer.write(captureOf(dir.path(), {sourceOf("a", gops)}, "same")).manifest == dir.path() / "same.tplp");
	CHECK(writer.write(captureOf(dir.path(), {sourceOf("a", gops)}, "same")).manifest ==
	      dir.path() / "same (2).tplp");
	// A manifest a crash left half written keeps its name until a scan deletes it.
	File(dir.path() / "same (3).tplp.part", File::Mode::CreateNew).close();
	CHECK(writer.write(captureOf(dir.path(), {sourceOf("a", gops)}, "same")).manifest ==
	      dir.path() / "same (4).tplp");
	CHECK(writer.write(captureOf(dir.path(), {sourceOf("a", gops)}, "a/b")).manifest == dir.path() / "a_b.tplp");
	// A stem at the length limit still gets its number.
	const std::string longStem(200, 's');
	CHECK(writer.write(captureOf(dir.path(), {sourceOf("a", gops)}, longStem)).manifest ==
	      dir.path() / (std::string(120, 's') + ".tplp"));
	CHECK(writer.write(captureOf(dir.path(), {sourceOf("a", gops)}, longStem)).manifest ==
	      dir.path() / (std::string(116, 's') + " (2).tplp"));
}

TEST_CASE("a replay never replaces a file that takes its name while it is written")
{
	TempDirectory dir;
	requireLinks(dir.path());
	plan = HookPlan{.raced = dir.path() / "same.tplp"};
	const ClaimHookScope hook(planHook);
	const WrittenReplay written = ReplayWriter().write(captureOf(dir.path(), {sourceOf("a", makeGops(2))}, "same"));
	CHECK(plan.raced.empty());
	CHECK(written.manifest == dir.path() / "same (2).tplp");
	CHECK(fs::is_symlink(dir.path() / "same.tplp"));
	CHECK_FALSE(fs::exists(dir.path() / "same.tplp.part"));
	CHECK_FALSE(fs::exists(dir.path() / "nothing"));
}

TEST_CASE("a replay never deletes what has the name of its half-written file")
{
	TempDirectory dir;
	requireLinks(dir.path());
	plan = HookPlan{.raced = dir.path() / "same.tplp.part", .atCreate = true};
	const ClaimHookScope hook(planHook);
	const WrittenReplay written = ReplayWriter().write(captureOf(dir.path(), {sourceOf("a", makeGops(2))}, "same"));
	CHECK(plan.raced.empty());
	CHECK(written.manifest == dir.path() / "same (2).tplp");
	CHECK(fs::is_symlink(dir.path() / "same.tplp.part"));
	CHECK_FALSE(fs::exists(dir.path() / "same.tplp"));
	CHECK_FALSE(fs::exists(dir.path() / "nothing"));
}

TEST_CASE("a replay takes the next number past a link at either of its names")
{
	for (const std::string name : {"same.tplp", "same.tplp.part"}) {
		// A link to itself is a loop, which cannot be followed at all.
		for (const bool loop : {false, true}) {
			CAPTURE(name, loop);
			TempDirectory dir;
			std::error_code error;
			fs::create_symlink(loop ? fs::path(name) : dir.path() / "nothing", dir.path() / name, error);
			if (error) {
				SKIP("links cannot be made here: " << error.message());
			}
			const WrittenReplay written =
				ReplayWriter().write(captureOf(dir.path(), {sourceOf("a", makeGops(2))}, "same"));
			CHECK(written.manifest == dir.path() / "same (2).tplp");
			CHECK(fs::is_symlink(dir.path() / name));
			CHECK_FALSE(fs::exists(dir.path() / "nothing"));
		}
	}
}

#ifndef _WIN32
TEST_CASE("a replay is published where the file system can neither rename exclusively nor link")
{
	TempDirectory dir;
	const Gops gops = makeGops(2);
	plan = HookPlan{.renameError = EINVAL, .linkError = ENOSYS};
	const ClaimHookScope hook(planHook);
	ReplayWriter writer;
	const WrittenReplay first = writer.write(captureOf(dir.path(), {sourceOf("a", gops)}, "same"));
	CHECK(first.manifest == dir.path() / "same.tplp");
	const std::optional<ReplayIndex> index = readManifest(first.manifest);
	REQUIRE(index);
	requireReadsBack(first.manifest, index->sources[0], gops);

	// What another writer puts at the name before the look keeps it, a link to nothing too.
	plan.raced = dir.path() / "same (2).tplp";
	const WrittenReplay second = writer.write(captureOf(dir.path(), {sourceOf("a", gops)}, "same"));
	CHECK(plan.raced.empty());
	CHECK(second.manifest == dir.path() / "same (3).tplp");
	CHECK(fs::is_symlink(dir.path() / "same (2).tplp"));
	CHECK_FALSE(fs::exists(dir.path() / "same (2).tplp.part"));
}
#endif

#ifndef _WIN32

TEST_CASE("a replay whose folder cannot be flushed once it has its name is written, with a warning")
{
	// Published by an exclusive rename, a link, and a plain rename.
	for (const auto &[renameError, linkError] :
	     std::initializer_list<std::pair<int, int>>{{0, 0}, {EINVAL, 0}, {EINVAL, EPERM}}) {
		CAPTURE(renameError, linkError);
		TempDirectory base;
		const fs::path folder = base.path() / "Liga";
		const Gops gops = makeGops(4);
		ReplayWriter writer;
		CHECK(writer.write(captureOf(folder, {sourceOf("a", slice(gops, 0, 2))}, "first")).warning.empty());

		plan = HookPlan{.renameError = renameError, .linkError = linkError, .unflushed = folder};
		std::optional<WrittenReplay> second;
		{
			const ClaimHookScope hook(planHook);
			CHECK_NOTHROW(second = writer.write(captureOf(folder, {sourceOf("a", gops)}, "second")));
		}
		REQUIRE(second);
		CHECK(second->warning == "cannot flush the directory " + tapeloop::utf8FromPath(folder) + ": " +
						 std::generic_category().message(EIO));
		CHECK(second->manifest == folder / "second.tplp");
		CHECK_FALSE(fs::exists(folder / "second.tplp.part"));

		const tapeloop::ReplayScan scan = tapeloop::scanReplays(base.path());
		CHECK(scan.errors.empty());
		REQUIRE(scan.replays.size() == 2);
		CHECK(scan.replays[1].manifest == second->manifest);
		CHECK(scan.replays[1].intact);
		CHECK(scan.replays[1].id == second->index.id);

		// Its GOPs were on the disk before its manifest, so the next capture shares them.
		const WrittenReplay third = writer.write(captureOf(folder, {sourceOf("a", gops)}, "third"));
		CHECK(third.warning.empty());
		CHECK(third.gopsShared == 4);
		requireReadsBack(third.manifest, third.index.sources[0], gops);
	}
}

TEST_CASE("a replay published with a link is written when its temporary name stays")
{
	TempDirectory base;
	const fs::path folder = base.path() / "Liga";
	plan = HookPlan{.renameError = EINVAL, .unlinkError = EACCES};
	std::optional<WrittenReplay> written;
	{
		const ClaimHookScope hook(planHook);
		CHECK_NOTHROW(written = ReplayWriter().write(captureOf(folder, {sourceOf("a", makeGops(2))}, "goal")));
	}
	REQUIRE(written);
	CHECK(written->warning.empty());
	CHECK(written->manifest == folder / "goal.tplp");

	const tapeloop::ReplayScan scan = tapeloop::scanReplays(base.path());
	CHECK(scan.removed == std::vector<fs::path>{folder / "goal.tplp.part"});
	REQUIRE(scan.replays.size() == 1);
	CHECK(scan.replays[0].manifest == written->manifest);
	CHECK(scan.replays[0].intact);
}

TEST_CASE("a capture whose new segments' folder cannot be flushed fails before it has a manifest")
{
	TempDirectory base;
	const fs::path folder = base.path() / "Liga";
	const Gops gops = makeGops(2);
	ReplayWriter writer;
	writer.write(captureOf(folder, {sourceOf("a", gops)}, "first"));

	plan = HookPlan{.unflushed = folder / "data"};
	{
		const ClaimHookScope hook(planHook);
		CHECK_THROWS_AS(writer.write(captureOf(folder, {sourceOf("b", gops)}, "second")), std::system_error);
	}
	CHECK_FALSE(fs::exists(folder / "second.tplp"));
	CHECK_FALSE(fs::exists(folder / "second.tplp.part"));
	CHECK(tapeloop::scanReplays(base.path()).replays.size() == 1);

	const WrittenReplay again = writer.write(captureOf(folder, {sourceOf("b", gops)}, "second"));
	CHECK(again.warning.empty());
	CHECK(again.gopsAppended == 2);
}

#endif

TEST_CASE("a writer appends only to segments it created")
{
	TempDirectory dir;
	const Gops gops = makeGops(4);
	const WrittenReplay before = ReplayWriter().write(captureOf(dir.path(), {sourceOf("a", gops)}, "before"));
	// As after OBS restarts with the broadcast folder of the same minute.
	ReplayWriter writer;
	const WrittenReplay after = writer.write(captureOf(dir.path(), {sourceOf("a", gops)}, "after"));
	CHECK(after.gopsAppended == 4);
	CHECK(segmentsOf(dir.path()) == std::vector<std::string>{"a-000001.tpls", "a-000002.tpls"});
	const std::optional<ReplayIndex> first = readManifest(before.manifest);
	const std::optional<ReplayIndex> second = readManifest(after.manifest);
	REQUIRE(first);
	REQUIRE(second);
	requireReadsBack(before.manifest, first->sources[0], gops);
	requireReadsBack(after.manifest, second->sources[0], gops);
}

namespace {

// Segments that end after two GOPs of the synthetic encoder.
ReplayWriterConfig twoGopsPerSegment(const Gops &gops)
{
	ReplayWriterConfig config;
	config.segmentBytes = tapeloop::kReplayAlignment + tapeloop::runChunkSize(*gops.front()) +
			      2 * tapeloop::gopChunkSize(*gops.front());
	return config;
}

void requireOnDisk(const WrittenReplay &replay, const Gops &gops)
{
	CHECK(tapeloop::segmentsExist(replay.manifest, replay.index));
	const std::optional<ReplayIndex> index = readManifest(replay.manifest);
	REQUIRE(index);
	requireReadsBack(replay.manifest, index->sources[0], gops);
}

} // namespace

TEST_CASE("replays captured after the files of their broadcast were deleted have their footage")
{
	TempDirectory dir;
	const fs::path folder = dir.path() / "Liga 2026-10-09 21-00";
	const Gops gops = makeGops(12);
	ReplayWriter writer;
	writer.write(captureOf(folder, {sourceOf("a", slice(gops, 0, 4))}, "one"));
	fs::remove_all(GENERATE(false, true) ? folder : folder / "data");

	// Two of its GOPs were in the deleted segment.
	const WrittenReplay two = writer.write(captureOf(folder, {sourceOf("a", slice(gops, 2, 6))}, "two"));
	CHECK(two.gopsAppended == 4);
	const WrittenReplay three = writer.write(captureOf(folder, {sourceOf("a", slice(gops, 8, 12))}, "three"));
	CHECK(three.gopsAppended == 4);
	requireOnDisk(two, slice(gops, 2, 6));
	requireOnDisk(three, slice(gops, 8, 12));

	// What was written since is shared as before.
	const WrittenReplay four = writer.write(captureOf(folder, {sourceOf("a", slice(gops, 4, 12))}, "four"));
	CHECK(four.gopsShared == 6);
	requireOnDisk(four, slice(gops, 4, 12));
}

TEST_CASE("a capture that shares nothing with a deleted segment does not go on in it")
{
	TempDirectory dir;
	const Gops gops = makeGops(8);
	ReplayWriter writer;
	writer.write(captureOf(dir.path(), {sourceOf("a", slice(gops, 0, 4))}, "one"));
	fs::remove(dir.path() / "data" / "a-000001.tpls");
	requireOnDisk(writer.write(captureOf(dir.path(), {sourceOf("a", slice(gops, 4, 8))}, "two")),
		      slice(gops, 4, 8));
}

TEST_CASE("a replay whose segments were deleted never finds the footage of another under their names")
{
	TempDirectory dir;
	const Gops gops = makeGops(12);
	ReplayWriter writer(twoGopsPerSegment(gops));
	const fs::path data = dir.path() / "data";
	// The second segment has room for another GOP.
	const WrittenReplay one = writer.write(captureOf(dir.path(), {sourceOf("a", slice(gops, 0, 3))}, "one"));
	REQUIRE(segmentsOf(dir.path()) == std::vector<std::string>{"a-000001.tpls", "a-000002.tpls"});

	uint32_t lastDeleted = 2;
	SECTION("all of them")
	{
		fs::remove_all(data);
	}
	SECTION("the first")
	{
		fs::remove(data / "a-000001.tpls");
		lastDeleted = 1;
	}
	SECTION("the open one")
	{
		fs::remove(data / "a-000002.tpls");
	}

	// Enough segments to take every number that is free again.
	const WrittenReplay two = writer.write(captureOf(dir.path(), {sourceOf("a", slice(gops, 3, 12))}, "two"));
	requireOnDisk(two, slice(gops, 3, 12));
	CHECK_FALSE(tapeloop::segmentsExist(one.manifest, one.index));
	for (const tapeloop::StoredGop &gop : two.index.sources[0].gops) {
		CHECK(gop.segment > lastDeleted);
	}
}

TEST_CASE("the numbers of deleted segments stay taken after a capture that fails")
{
	TempDirectory dir;
	const Gops gops = makeGops(6);
	ReplayWriter writer;
	const WrittenReplay one = writer.write(captureOf(dir.path(), {sourceOf("a", slice(gops, 0, 2))}, "one"));
	fs::remove_all(dir.path() / "data");
	{
		plan = {.createError = ENOSPC};
		const ClaimHookScope hook(planHook);
		CHECK_THROWS_AS(writer.write(captureOf(dir.path(), {sourceOf("a", slice(gops, 0, 4))}, "two")),
				std::system_error);
	}
	const WrittenReplay three = writer.write(captureOf(dir.path(), {sourceOf("a", gops)}, "three"));
	CHECK(three.gopsAppended == 6);
	requireOnDisk(three, gops);
	CHECK_FALSE(tapeloop::segmentsExist(one.manifest, one.index));
}

TEST_CASE("only the GOPs of a deleted segment are written again")
{
	TempDirectory dir;
	const Gops gops = makeGops(6);
	ReplayWriter writer(twoGopsPerSegment(gops));
	const WrittenReplay one = writer.write(captureOf(dir.path(), {sourceOf("a", gops)}, "one"));
	REQUIRE(segmentsOf(dir.path()) == std::vector<std::string>{"a-000001.tpls", "a-000002.tpls", "a-000003.tpls"});
	// The last one is open.
	const uint32_t deleted = GENERATE(1U, 2U, 3U);
	CAPTURE(deleted);
	fs::remove(tapeloop::segmentPath(one.manifest, one.index.sources[0], deleted));

	const WrittenReplay two = writer.write(captureOf(dir.path(), {sourceOf("a", gops)}, "two"));
	CHECK(two.gopsShared == 4);
	CHECK(two.gopsAppended == 2);
	for (size_t i = 0; i < gops.size(); ++i) {
		const uint32_t before = one.index.sources[0].gops[i].segment;
		CHECK(two.index.sources[0].gops[i].segment == (before == deleted ? 4 : before));
	}
	requireOnDisk(two, gops);
}

TEST_CASE("a capture looks up each segment of its sources once")
{
	TempDirectory dir;
	const Gops gops = makeGops(200);
	ReplayWriterConfig config;
	// The header, a RUN chunk and fifty GOP chunks.
	config.segmentBytes = tapeloop::kReplayAlignment + tapeloop::runChunkSize(*gops.front()) +
			      50 * tapeloop::gopChunkSize(*gops.front());
	ReplayWriter writer(config);
	const size_t start = tapeloop::segmentLookups();
	writer.write(captureOf(dir.path(), {sourceOf("a", gops), sourceOf("b", gops)}, "one"));
	// The writer had no segment yet.
	CHECK(tapeloop::segmentLookups() == start);
	REQUIRE(segmentsOf(dir.path()).size() == 8);

	const WrittenReplay two = writer.write(captureOf(dir.path(), {sourceOf("a", gops)}, "two"));
	CHECK(two.gopsShared == 200);
	CHECK(tapeloop::segmentLookups() - start == 4);
}

TEST_CASE("a segment that cannot be looked at counts as there")
{
	TempDirectory dir;
	requireLinks(dir.path());
	const Gops gops = makeGops(6);
	ReplayWriter writer(twoGopsPerSegment(gops));
	writer.write(captureOf(dir.path(), {sourceOf("a", slice(gops, 0, 3))}, "one"));
	// A link that leads to itself fails the lookup, as a drive that answers with an error
	// does. The first segment is full and the second is open.
	for (const char *name : {"a-000001.tpls", "a-000002.tpls"}) {
		fs::rename(dir.path() / "data" / name, dir.path() / name);
		fs::create_symlink(name, dir.path() / "data" / name);
	}
	const WrittenReplay two = writer.write(captureOf(dir.path(), {sourceOf("a", slice(gops, 0, 4))}, "two"));
	CHECK(two.gopsShared == 3);
	CHECK(two.gopsAppended == 1);
	for (const char *name : {"a-000001.tpls", "a-000002.tpls"}) {
		fs::remove(dir.path() / "data" / name);
		fs::rename(dir.path() / name, dir.path() / "data" / name);
	}
	CHECK(segmentsOf(dir.path()) == std::vector<std::string>{"a-000001.tpls", "a-000002.tpls"});
	requireOnDisk(two, slice(gops, 0, 4));
}

namespace {

std::vector<fs::path> flushedFolders;

// Records the folders flushed, those whose flush planHook makes fail included.
int recordFlush(std::string_view call, const fs::path &path) noexcept
{
	if (call == "directory flush") {
		flushedFolders.push_back(path);
	}
	return planHook(call, path);
}

bool wasFlushed(const fs::path &folder)
{
	return std::find(flushedFolders.begin(), flushedFolders.end(), folder) != flushedFolders.end();
}

bool names(const std::string &warning, const fs::path &folder)
{
	return warning.find(tapeloop::utf8FromPath(folder) + ": ") != std::string::npos;
}

#ifndef _WIN32
// Leaves the owner of a folder only these permissions for as long as the object lives,
// and all of them after, so that it can be removed.
class FolderPermissions {
public:
	FolderPermissions(fs::path folder, fs::perms permissions) : folder_(std::move(folder))
	{
		fs::permissions(folder_, permissions);
	}
	~FolderPermissions()
	{
		std::error_code ignored;
		fs::permissions(folder_, fs::perms::owner_all, ignored);
	}
	FolderPermissions(const FolderPermissions &) = delete;
	FolderPermissions &operator=(const FolderPermissions &) = delete;

private:
	fs::path folder_;
};
#endif

} // namespace

TEST_CASE("a new base folder is made durable in the folder that holds it")
{
	TempDirectory dir;
	const fs::path recordings = dir.path() / "Videos";
	fs::create_directory(recordings);
	const fs::path base = recordings / "Tapeloop";
	const fs::path first = base / "Liga 2026-10-09 21-00";
	const fs::path second = base / "Copa 2026-10-10 21-00";
	plan = {};
	const ClaimHookScope hook(recordFlush);

	flushedFolders.clear();
	ReplayWriter().write(captureOf(first, {sourceOf("a", makeGops(2))}));
	// Each folder that gained an entry, the recording folder that already existed too.
	CHECK(wasFlushed(recordings));
	CHECK(wasFlushed(base));
	CHECK(wasFlushed(first));
	CHECK(wasFlushed(first / "data"));
	CHECK_FALSE(wasFlushed(dir.path()));

	// Under a base folder that exists the recording folder gains nothing.
	flushedFolders.clear();
	ReplayWriter().write(captureOf(second, {sourceOf("a", makeGops(2))}));
	CHECK(wasFlushed(base));
	CHECK(wasFlushed(second));
	CHECK(wasFlushed(second / "data"));
	CHECK_FALSE(wasFlushed(recordings));
}

#ifndef _WIN32
TEST_CASE("a recording folder that cannot be read still takes a new base folder")
{
	if (::geteuid() == 0) {
		SKIP("root reads every folder");
	}
	TempDirectory dir;
	const fs::path recordings = dir.path() / "Videos";
	fs::create_directory(recordings);
	const FolderPermissions permissions(recordings, fs::perms::owner_write | fs::perms::owner_exec);
	const fs::path base = recordings / "Tapeloop";
	const fs::path folder = base / "Liga 2026-10-09 21-00";
	plan = {};
	const ClaimHookScope hook(recordFlush);

	flushedFolders.clear();
	ReplayWriter writer;
	const Gops gops = makeGops(2);
	const WrittenReplay first = writer.write(captureOf(folder, {sourceOf("a", gops)}, "one"));
	CHECK(readManifest(first.manifest));
	CHECK(names(first.warning, recordings));
	CHECK(wasFlushed(base));
	CHECK(wasFlushed(folder));

	// It still cannot be flushed for the next one, which is in it as well.
	CHECK(names(writer.write(captureOf(folder, {sourceOf("a", gops)}, "two")).warning, recordings));
	fs::permissions(recordings, fs::perms::owner_all);
	CHECK(writer.write(captureOf(folder, {sourceOf("a", gops)}, "three")).warning.empty());
}

TEST_CASE("a capture fails when access to the folder of its segments is refused")
{
	if (::geteuid() == 0) {
		SKIP("root reads every folder");
	}
	TempDirectory dir;
	const Gops gops = makeGops(2);
	ReplayWriter writer;
	const WrittenReplay one = writer.write(captureOf(dir.path(), {sourceOf("a", gops)}, "one"));
	{
		const FolderPermissions permissions(dir.path() / "data", fs::perms::none);
		CHECK_THROWS_AS(writer.write(captureOf(dir.path(), {sourceOf("a", gops)}, "two")), std::system_error);
	}
	requireOnDisk(one, gops);
	requireOnDisk(writer.write(captureOf(dir.path(), {sourceOf("a", gops)}, "three")), gops);
}
#endif

namespace {

// A folder with every broadcast, and in one of them two replays that share the segments of
// "a" and a third that has one of "b" too.
struct Broadcast {
	Broadcast()
	{
		const Gops gops = makeGops(4);
		ReplayWriter writer(twoGopsPerSegment(gops));
		add(writer.write(captureOf(folder, {sourceOf("a", slice(gops, 0, 2))}, "one")), 1);
		add(writer.write(captureOf(folder, {sourceOf("a", gops)}, "two")), 2);
		add(writer.write(captureOf(folder, {sourceOf("a", gops), sourceOf("b", slice(gops, 0, 2))}, "three")),
		    3);
	}

	void add(const WrittenReplay &written, uint64_t id)
	{
		replays.push_back({id, tapeloop::segmentNamesOf(written.index)});
	}
	std::vector<uint64_t> missing() const { return tapeloop::replaysMissingSegments(folder, replays); }

	TempDirectory dir;
	const fs::path base = dir.path() / "Tapeloop";
	const fs::path folder = base / "Liga 2026-10-09 21-00";
	const fs::path data = folder / "data";
	std::vector<tapeloop::ReplaySegments> replays;
};

} // namespace

TEST_CASE("the replays of a deleted segment are told from the others")
{
	const Broadcast broadcast;
	REQUIRE(broadcast.replays[0].names == std::vector<std::string>{"a-000001.tpls"});
	REQUIRE(broadcast.replays[2].names ==
		std::vector<std::string>{"a-000001.tpls", "a-000002.tpls", "b-000001.tpls"});
	const size_t start = tapeloop::segmentLookups();
	CHECK(broadcast.missing().empty());
	// Each segment once, however many replays share it.
	CHECK(tapeloop::segmentLookups() - start == 3);

	SECTION("a segment one of them has")
	{
		REQUIRE(fs::remove(broadcast.data / "b-000001.tpls"));
		CHECK(broadcast.missing() == std::vector<uint64_t>{3});
	}
	SECTION("a segment two of them have")
	{
		REQUIRE(fs::remove(broadcast.data / "a-000002.tpls"));
		CHECK(broadcast.missing() == std::vector<uint64_t>{2, 3});
	}
	SECTION("a folder in place of a segment")
	{
		REQUIRE(fs::remove(broadcast.data / "a-000002.tpls"));
		fs::create_directory(broadcast.data / "a-000002.tpls");
		CHECK(broadcast.missing() == std::vector<uint64_t>{2, 3});
	}
	SECTION("the whole broadcast")
	{
		fs::remove_all(broadcast.folder);
		CHECK(broadcast.missing() == std::vector<uint64_t>{1, 2, 3});
	}
	SECTION("a manifest alone")
	{
		REQUIRE(fs::remove(broadcast.folder / "one.tplp"));
		CHECK(broadcast.missing().empty());
	}
}

TEST_CASE("no replay is called lost while the folder of every broadcast is gone")
{
	const Broadcast broadcast;
	// As when its drive is unplugged.
	const fs::path away = broadcast.dir.path() / "away";
	fs::rename(broadcast.base, away);
	CHECK(broadcast.missing().empty());
	fs::rename(away, broadcast.base);
	CHECK(broadcast.missing().empty());
	fs::remove_all(broadcast.folder);
	CHECK(broadcast.missing().size() == 3);
}

TEST_CASE("a replay is not called lost for a segment that cannot be looked at")
{
	const Broadcast broadcast;
	SECTION("the lookup fails")
	{
		requireLinks(broadcast.dir.path());
		const fs::path segment = broadcast.data / "a-000001.tpls";
		REQUIRE(fs::remove(segment));
		fs::create_symlink(segment.filename(), segment);
		CHECK(broadcast.missing().empty());
	}
#ifndef _WIN32
	SECTION("access is refused")
	{
		if (::geteuid() == 0) {
			SKIP("root reads every folder");
		}
		const FolderPermissions permissions(broadcast.data, fs::perms::none);
		CHECK(broadcast.missing().empty());
	}
#endif
}

TEST_CASE("a self-contained replay has no segments to look for")
{
	tapeloop::ReplayIndex index;
	index.sources.emplace_back();
	index.sources.back().key = "a";
	index.sources.back().gops.push_back({});
	index.sources.back().gops.back().segment = tapeloop::kOwnFile;
	CHECK(tapeloop::segmentNamesOf(index).empty());
	index.sources.back().gops.back().segment = 7;
	CHECK(tapeloop::segmentNamesOf(index) == std::vector<std::string>{"a-000007.tpls"});
}

TEST_CASE("only the refusal to open the recording folder leaves it unflushed")
{
	TempDirectory dir;
	const fs::path recordings = dir.path() / "Videos";
	fs::create_directory(recordings);
	const fs::path base = recordings / "Tapeloop";
	const ReplayCapture capture = captureOf(base / "Liga 2026-10-09 21-00", {sourceOf("a", makeGops(2))});
	const ClaimHookScope hook(planHook);
	ReplayWriter writer;

	SECTION("refused for the recording folder")
	{
		plan = {.unflushed = recordings, .flushError = GENERATE(EACCES, EPERM)};
		const WrittenReplay written = writer.write(capture);
		CHECK(readManifest(written.manifest));
		CHECK(names(written.warning, recordings));
	}
	SECTION("refused for a folder the capture made")
	{
		plan = {.unflushed = base, .flushError = EACCES};
		CHECK_THROWS_AS(writer.write(capture), std::system_error);
	}
	SECTION("a disk error in the recording folder")
	{
		plan = {.unflushed = recordings};
		CHECK_THROWS_AS(writer.write(capture), std::system_error);
	}
}

TEST_CASE("the next captures flush a folder that one could not, and warn until they do")
{
	TempDirectory dir;
	const fs::path recordings = dir.path() / "Videos";
	fs::create_directory(recordings);
	const fs::path base = recordings / "Tapeloop";
	const fs::path folder = base / "Liga 2026-10-09 21-00";
	const Gops gops = makeGops(2);
	const auto capture = [&gops](const fs::path &into, const char *stem) {
		return captureOf(into, {sourceOf("a", gops)}, stem);
	};
	const ClaimHookScope hook(recordFlush);
	ReplayWriter writer;

	plan = {.unflushed = base};
	CHECK_THROWS_AS(writer.write(capture(folder, "one")), std::system_error);
	flushedFolders.clear();
	const WrittenReplay second = writer.write(capture(folder, "two"));
	CHECK(readManifest(second.manifest));
	CHECK(names(second.warning, base));
	// The failure left out the folder after it, which gained the base folder.
	CHECK(wasFlushed(recordings));

	plan = {};
	flushedFolders.clear();
	CHECK(writer.write(capture(folder, "three")).warning.empty());
	CHECK(wasFlushed(base));
	flushedFolders.clear();
	CHECK(writer.write(capture(folder, "four")).warning.empty());
	CHECK_FALSE(wasFlushed(base));
}

TEST_CASE("a folder that cannot be flushed is warned of for every broadcast in it")
{
	TempDirectory dir;
	const fs::path recordings = dir.path() / "Videos";
	fs::create_directory(recordings);
	const fs::path base = recordings / "Tapeloop";
	const CaptureSource source = sourceOf("a", makeGops(2));
	plan = {.unflushed = recordings, .flushError = EACCES};
	const ClaimHookScope hook(planHook);
	ReplayWriter writer;
	CHECK(names(writer.write(captureOf(base / "Liga 2026-10-09 21-00", {source})).warning, recordings));
	CHECK(names(writer.write(captureOf(base / "Copa 2026-10-10 21-00", {source})).warning, recordings));
	CHECK(writer.write(captureOf(dir.path() / "Elsewhere", {source})).warning.empty());
}

TEST_CASE("a folder that gains several broadcasts is named once in a warning")
{
	TempDirectory dir;
	const CaptureSource source = sourceOf("a", makeGops(2));
	plan = {.unflushed = dir.path(), .flushError = EACCES};
	const ClaimHookScope hook(planHook);
	ReplayWriter writer;
	const WrittenReplay first = writer.write(captureOf(dir.path() / "Liga 2026-10-09 21-00", {source}));
	CHECK(names(first.warning, dir.path()));
	const WrittenReplay second = writer.write(captureOf(dir.path() / "Copa 2026-10-10 21-00", {source}));
	CHECK(second.warning == first.warning);
}

TEST_CASE("folders made for a capture that could not make them all are flushed by the next")
{
	TempDirectory dir;
	const fs::path recordings = dir.path() / "Videos";
	fs::create_directory(recordings);
	const fs::path base = recordings / "Tapeloop";
	const CaptureSource source = sourceOf("a", makeGops(2));
	plan = {};
	const ClaimHookScope hook(recordFlush);
	ReplayWriter writer;

	flushedFolders.clear();
	// Longer than a file system takes, so only the base folder can be made.
	CHECK_THROWS_AS(writer.write(captureOf(base / std::string(300, 'x'), {source})), std::system_error);
	REQUIRE(fs::is_directory(base));
	CHECK_FALSE(wasFlushed(recordings));

	CHECK(writer.write(captureOf(base / "Liga 2026-10-09 21-00", {source})).warning.empty());
	CHECK(wasFlushed(recordings));
}

TEST_CASE("the warning of a capture that fails later goes to the next")
{
	TempDirectory dir;
	const fs::path recordings = dir.path() / "Videos";
	fs::create_directory(recordings);
	const ReplayCapture capture =
		captureOf(recordings / "Tapeloop" / "Liga 2026-10-09 21-00", {sourceOf("a", makeGops(2))});
	const ClaimHookScope hook(planHook);
	ReplayWriter writer;

	plan = {.createError = ENOSPC, .unflushed = recordings, .flushError = EACCES};
	CHECK_THROWS_AS(writer.write(capture), std::system_error);
	plan.createError = 0;
	const WrittenReplay written = writer.write(capture);
	CHECK(readManifest(written.manifest));
	CHECK(names(written.warning, recordings));
}

TEST_CASE("a capture that runs out of memory publishes no replay")
{
	if (!tapeloop::test::kAllocationFailures) {
		SKIP("allocation failures cannot be injected in this configuration");
	}
	const bool unflushed = GENERATE(false, true);
	const Gops gops = makeGops(4);
	// Fails in turn each allocation of a capture, until one gets by without reaching the
	// one that would fail. The writer knows the source already: for a new one it lists the
	// folder, and libstdc++ ends the process when a directory_iterator runs out of memory.
	bool failed = true;
	for (size_t skip = 0; failed; ++skip) {
		CAPTURE(unflushed, skip);
		REQUIRE(skip < 5000);
		TempDirectory dir;
		ReplayWriter writer;
		writer.write(captureOf(dir.path(), {sourceOf("a", slice(gops, 0, 2))}, "first"));
		const ReplayCapture capture = captureOf(dir.path(), {sourceOf("a", gops)}, "second");
		plan = {.unflushed = unflushed ? dir.path() : fs::path()};
		const ClaimHookScope hook(planHook);
		std::optional<WrittenReplay> written;
		{
			const tapeloop::test::AllocationFailure failure(skip);
			try {
				written = writer.write(capture);
				// NOLINTNEXTLINE(bugprone-empty-catch): what it leaves on the disk is checked below.
			} catch (const std::exception &) {
			}
			failed = failure.triggered();
		}
		CHECK((failed || written));
		CHECK(fs::exists(dir.path() / "second.tplp") == written.has_value());
		CHECK_FALSE(fs::exists(dir.path() / "second.tplp.part"));
#ifndef _WIN32
		CHECK((!written || written->warning.empty() == !unflushed));
#endif
	}
}

TEST_CASE("segment names planted at the top of the numbers leave the numbering as it was")
{
	TempDirectory dir;
	const Gops a = makeGops(2);
	const Gops b = makeGops(2, 40);
	ReplayWriter().write(captureOf(dir.path(), {sourceOf("a", a)}, "before"));
	// Anyone who can write to the folder can add these, with keys read from the names of
	// other segments: kOwnFile - 1 and kOwnFile itself, and a run of numbers up to it.
	for (const char *name : {"a-4294967294.tpls", "a-4294967295.tpls", "b-4294967293.tpls", "b-4294967294.tpls"}) {
		File(dir.path() / "data" / name, File::Mode::CreateNew).close();
	}
	const WrittenReplay after =
		ReplayWriter().write(captureOf(dir.path(), {sourceOf("a", a), sourceOf("b", b)}, "after"));
	CHECK(segmentsOf(dir.path()) == std::vector<std::string>{"a-000001.tpls", "a-000002.tpls", "a-4294967294.tpls",
								 "a-4294967295.tpls", "b-000001.tpls",
								 "b-4294967293.tpls", "b-4294967294.tpls"});
	const std::optional<ReplayIndex> index = tapeloop::readReplayIndex(after.manifest);
	REQUIRE(index);
	REQUIRE(index->sources.size() == 2);
	CHECK(index->sources[0].gops.front().segment == 2);
	CHECK(index->sources[1].gops.front().segment == 1);
	requireReadsBack(after.manifest, index->sources[0], a);
	requireReadsBack(after.manifest, index->sources[1], b);
}

TEST_CASE("a segment name taken since the writer listed the folder is passed over")
{
	TempDirectory dir;
	const Gops gops = makeGops(2);
	ReplayWriterConfig config;
	// One GOP per segment.
	config.segmentBytes = tapeloop::kReplayAlignment;
	ReplayWriter writer(config);
	writer.write(captureOf(dir.path(), {sourceOf("a", slice(gops, 0, 1))}, "one"));
	File(dir.path() / "data" / "a-000002.tpls", File::Mode::CreateNew).close();
	const WrittenReplay two = writer.write(captureOf(dir.path(), {sourceOf("a", gops)}, "two"));
	CHECK(segmentsOf(dir.path()) == std::vector<std::string>{"a-000001.tpls", "a-000002.tpls", "a-000003.tpls"});
	CHECK(fs::file_size(dir.path() / "data" / "a-000002.tpls") == 0);
	const std::optional<ReplayIndex> index = readManifest(two.manifest);
	REQUIRE(index);
	CHECK(index->sources[0].gops[0].segment == 1);
	CHECK(index->sources[0].gops[1].segment == 3);
	requireReadsBack(two.manifest, index->sources[0], gops);
}

TEST_CASE("a gap among segment names planted at the top of the numbers is not used")
{
	TempDirectory dir;
	const Gops gops = makeGops(2);
	ReplayWriterConfig config;
	config.segmentBytes = tapeloop::kReplayAlignment;
	fs::create_directories(dir.path() / "data");
	// 4294967293 is free, but nothing is past 4294967294 for the second segment.
	File(dir.path() / "data" / "a-4294967292.tpls", File::Mode::CreateNew).close();
	File(dir.path() / "data" / "a-4294967294.tpls", File::Mode::CreateNew).close();
	const WrittenReplay written = ReplayWriter(config).write(captureOf(dir.path(), {sourceOf("a", gops)}));
	CHECK(segmentsOf(dir.path()) ==
	      std::vector<std::string>{"a-000001.tpls", "a-000002.tpls", "a-4294967292.tpls", "a-4294967294.tpls"});
	const std::optional<ReplayIndex> index = readManifest(written.manifest);
	REQUIRE(index);
	requireReadsBack(written.manifest, index->sources[0], gops);
}

TEST_CASE("a writer numbers segments past the middle without touching those of a replay there")
{
	TempDirectory dir;
	const Gops gops = makeGops(2);
	ReplayWriterConfig config;
	config.segmentBytes = tapeloop::kReplayAlignment;
	fs::create_directories(dir.path() / "data");
	// The highest number that counts.
	File(dir.path() / "data" / "a-2147483646.tpls", File::Mode::CreateNew).close();
	const WrittenReplay before = ReplayWriter(config).write(captureOf(dir.path(), {sourceOf("a", gops)}, "before"));
	const std::vector<uint8_t> first = fileBytes(dir.path() / "data" / "a-2147483647.tpls");
	const std::vector<uint8_t> second = fileBytes(dir.path() / "data" / "a-2147483648.tpls");

	// Another writer does not count the two segments, and finds their names taken.
	const WrittenReplay after = ReplayWriter(config).write(captureOf(dir.path(), {sourceOf("a", gops)}, "after"));
	CHECK(segmentsOf(dir.path()) == std::vector<std::string>{"a-2147483646.tpls", "a-2147483647.tpls",
								 "a-2147483648.tpls", "a-2147483649.tpls",
								 "a-2147483650.tpls"});
	CHECK(fileBytes(dir.path() / "data" / "a-2147483647.tpls") == first);
	CHECK(fileBytes(dir.path() / "data" / "a-2147483648.tpls") == second);
	for (const fs::path &manifest : {before.manifest, after.manifest}) {
		const std::optional<ReplayIndex> index = readManifest(manifest);
		REQUIRE(index);
		requireReadsBack(manifest, index->sources[0], gops);
	}
}

namespace {

std::string lowerCase(std::string text)
{
	for (char &c : text) {
		if (c >= 'A' && c <= 'Z') {
			c = static_cast<char>(c - 'A' + 'a');
		}
	}
	return text;
}

// Creates fail as on a file system that ignores letter case, as NTFS and APFS do by
// default, when the folder holds the name in any case.
int ignoringCaseHook(std::string_view call, const fs::path &path)
{
	if (call != "create") {
		return 0;
	}
	const std::string name = lowerCase(path.filename().string());
	for (const fs::directory_entry &entry : fs::directory_iterator(path.parent_path())) {
		if (lowerCase(entry.path().filename().string()) == name) {
#ifdef _WIN32
			return 80; // ERROR_FILE_EXISTS
#else
			return EEXIST;
#endif
		}
	}
	return 0;
}

} // namespace

TEST_CASE("a segment name taken in another letter case does not fail a capture")
{
	TempDirectory dir;
	const Gops gops = makeGops(2);
	fs::create_directories(dir.path() / "data");
	// The listing counts only names in the writer's own case, so 4294967294 looks free.
	File(dir.path() / "data" / "a-4294967293.tpls", File::Mode::CreateNew).close();
	File(dir.path() / "data" / "a-4294967294.TPLS", File::Mode::CreateNew).close();
	// The name after the first segment's looks free too.
	File(dir.path() / "data" / "a-000002.TPLS", File::Mode::CreateNew).close();
	const ClaimHookScope hook(ignoringCaseHook);
	ReplayWriterConfig config;
	config.segmentBytes = tapeloop::kReplayAlignment;
	const WrittenReplay written = ReplayWriter(config).write(captureOf(dir.path(), {sourceOf("a", gops)}));
	CHECK(segmentsOf(dir.path()) == std::vector<std::string>{"a-000001.tpls", "a-000002.TPLS", "a-000003.tpls",
								 "a-4294967293.tpls", "a-4294967294.TPLS"});
	const std::optional<ReplayIndex> index = readManifest(written.manifest);
	REQUIRE(index);
	requireReadsBack(written.manifest, index->sources[0], gops);
}

TEST_CASE("planted segment names that alternate between letter cases fail no capture")
{
	TempDirectory dir;
	const Gops gops = makeGops(2);
	fs::create_directories(dir.path() / "data");
	for (uint32_t pair = 0; pair < 4; ++pair) {
		const uint32_t number = 4294967294 - 2 * pair;
		File(dir.path() / "data" / ("a-" + std::to_string(number) + ".TPLS"), File::Mode::CreateNew).close();
		File(dir.path() / "data" / ("a-" + std::to_string(number - 1) + ".tpls"), File::Mode::CreateNew).close();
	}
	const ClaimHookScope hook(ignoringCaseHook);
	uint32_t captures = 0;
	// The second writer stands for OBS after a restart.
	for (int session = 0; session < 2; ++session) {
		ReplayWriter writer;
		for (int capture = 0; capture < 3; ++capture) {
			CAPTURE(session, capture);
			const std::string stem = "replay " + std::to_string(++captures);
			std::optional<WrittenReplay> written;
			CHECK_NOTHROW(written = writer.write(captureOf(dir.path(), {sourceOf("a", gops)}, stem)));
			if (!written) {
				continue;
			}
			const std::optional<ReplayIndex> index = readManifest(written->manifest);
			REQUIRE(index);
			CHECK(index->sources[0].gops.front().segment == static_cast<uint32_t>(session + 1));
			requireReadsBack(written->manifest, index->sources[0], gops);
		}
	}
}

TEST_CASE("a writer starts over in another broadcast folder")
{
	TempDirectory dir;
	const Gops gops = makeGops(4);
	ReplayWriter writer;
	writer.write(captureOf(dir.path() / "one", {sourceOf("a", gops)}));
	const WrittenReplay other = writer.write(captureOf(dir.path() / "two", {sourceOf("a", gops)}));
	CHECK(other.gopsAppended == 4);
	CHECK(segmentsOf(dir.path() / "two") == std::vector<std::string>{"a-000001.tpls"});
	const WrittenReplay back = writer.write(captureOf(dir.path() / "one", {sourceOf("a", gops)}, "again"));
	CHECK(back.gopsAppended == 4);
	CHECK(segmentsOf(dir.path() / "one") == std::vector<std::string>{"a-000001.tpls", "a-000002.tpls"});
}

TEST_CASE("a capture without frames is refused")
{
	TempDirectory dir;
	ReplayCapture capture = captureOf(dir.path(), {sourceOf("a", makeGops(1))});
	capture.sources.front().clip = Clip();
	ReplayWriter writer;
	CHECK_THROWS_AS(writer.write(capture), std::invalid_argument);
	capture.sources.clear();
	CHECK_THROWS_AS(writer.write(capture), std::invalid_argument);
	CHECK_FALSE(fs::exists(dir.path() / "data"));
}

TEST_CASE("a source without frames is left out of the replay")
{
	TempDirectory dir;
	ReplayCapture capture = captureOf(dir.path(), {sourceOf("a", makeGops(2)), sourceOf("b", makeGops(2))});
	capture.sources.front().clip = Clip();
	const WrittenReplay written = ReplayWriter().write(capture);
	REQUIRE(written.index.sources.size() == 1);
	CHECK(written.index.sources.front().key == "b");
	CHECK(segmentsOf(dir.path()) == std::vector<std::string>{"b-000001.tpls"});
}

TEST_CASE("a failed capture leaves earlier replays whole and the next one writes again")
{
	TempDirectory dir;
	const Gops a = makeGops(6);
	const Gops b = makeGops(6, 50);
	ReplayWriter writer;
	const WrittenReplay first = writer.write(captureOf(dir.path(), {sourceOf("a", slice(a, 0, 3))}, "first"));

	// A key too long for a segment header fails the capture after a and b were written.
	const CaptureSource broken = sourceOf(std::string(3500, 'x'), makeGops(1, 200));
	CHECK_THROWS_AS(writer.write(captureOf(dir.path(), {sourceOf("a", a), sourceOf("b", b), broken}, "second")),
			std::length_error);
	CHECK_FALSE(fs::exists(dir.path() / "second.tplp"));

	const WrittenReplay third = writer.write(captureOf(dir.path(), {sourceOf("a", a), sourceOf("b", b)}, "third"));
	// a's earlier GOPs are written again, into a segment of their own.
	CHECK(third.gopsAppended == 12);
	const std::vector<std::string> segments = segmentsOf(dir.path());
	CHECK(std::find(segments.begin(), segments.end(), "a-000002.tpls") != segments.end());
	CHECK(std::find(segments.begin(), segments.end(), "b-000002.tpls") != segments.end());

	const std::optional<ReplayIndex> before = readManifest(first.manifest);
	const std::optional<ReplayIndex> after = readManifest(third.manifest);
	REQUIRE(before);
	REQUIRE(after);
	requireReadsBack(first.manifest, before->sources[0], slice(a, 0, 3));
	requireReadsBack(third.manifest, after->sources[0], a);
	requireReadsBack(third.manifest, after->sources[1], b);
}

TEST_CASE("a broadcast folder that cannot be made fails the capture")
{
	TempDirectory dir;
	File(dir.path() / "taken", File::Mode::CreateNew).close();
	ReplayWriter writer;
	CHECK_THROWS_AS(writer.write(captureOf(dir.path() / "taken", {sourceOf("a", makeGops(1))})), std::system_error);
}

TEST_CASE("a capture whose tags do not fit is refused before anything is written")
{
	TempDirectory dir;
	ReplayCapture capture = captureOf(dir.path() / "Liga", {sourceOf("a", makeGops(2))});
	capture.tags = std::vector<std::string>(600, "Penalty");
	CHECK_THROWS_AS(ReplayWriter().write(capture), std::length_error);
	CHECK_FALSE(fs::exists(dir.path() / "Liga"));
}

TEST_CASE("tags go to the older slot of a manifest")
{
	TempDirectory dir;
	ReplayWriter writer;
	ReplayCapture capture = captureOf(dir.path(), {sourceOf("a", makeGops(2))});
	capture.tags = {"Goal"};
	const fs::path manifest = writer.write(capture).manifest;

	writer.writeTags(manifest, std::vector<std::string>{"Goal", "Foul"});
	CHECK(tapeloop::decodeTags(fileBytes(manifest)) == std::vector<std::string>{"Goal", "Foul"});
	writer.writeTags(manifest, std::vector<std::string>{"Save"});
	std::vector<uint8_t> bytes = fileBytes(manifest);
	CHECK(tapeloop::decodeTags(bytes) == std::vector<std::string>{"Save"});
	CHECK(tapeloop::nextTagWrite(bytes).generation == 4);
	CHECK(tapeloop::decodeManifest(bytes));

	// The slot of the last write is damaged as a torn write of it would leave it, and the
	// tags before that write come back.
	const tapeloop::TagWrite next = tapeloop::nextTagWrite(bytes);
	const uint64_t newer = next.offset == tapeloop::kTagSlotA ? tapeloop::kTagSlotB : tapeloop::kTagSlotA;
	File(manifest, File::Mode::ReadWrite).writeAt(newer, std::vector<uint8_t>(64, 0xEE));
	CHECK(tapeloop::decodeTags(fileBytes(manifest)) == std::vector<std::string>{"Goal", "Foul"});
}

TEST_CASE("tags reach a manifest whose slot holds the last generation")
{
	TempDirectory dir;
	ReplayWriter writer;
	ReplayCapture capture = captureOf(dir.path(), {sourceOf("a", makeGops(2))});
	capture.tags = {"Goal"};
	const fs::path manifest = writer.write(capture).manifest;
	const std::vector<std::string> last = {"Corner"};
	File(manifest, File::Mode::ReadWrite)
		.writeAt(tapeloop::kTagSlotA, tapeloop::encodeTagSlot(last, std::numeric_limits<uint64_t>::max()));
	REQUIRE(tapeloop::decodeTags(fileBytes(manifest)) == last);

	writer.writeTags(manifest, std::vector<std::string>{"Foul"});
	CHECK(tapeloop::decodeTags(fileBytes(manifest)) == std::vector<std::string>{"Foul"});
	writer.writeTags(manifest, std::vector<std::string>{"Save"});
	const std::vector<uint8_t> bytes = fileBytes(manifest);
	CHECK(tapeloop::decodeTags(bytes) == std::vector<std::string>{"Save"});
	CHECK(tapeloop::nextTagWrite(bytes).generation == 3);
	CHECK(tapeloop::decodeManifest(bytes));
}

namespace {

struct StepAt {
	FileStep step = FileStep::Write;
	uint64_t offset = 0;
	size_t size = 0;
	bool operator==(const StepAt &) const = default;
};

struct Cut {};

std::vector<StepAt> fileSteps;
size_t cutAt = 0;

void recordStep(FileStep step, uint64_t offset, size_t size)
{
	if (fileSteps.size() == cutAt) {
		throw Cut{};
	}
	fileSteps.push_back({step, offset, size});
}

// Records into fileSteps every write and flush of a File while it lives, and throws Cut
// in place of the step numbered cut, from 0, as a crash right before it would.
class RecordedSteps {
public:
	explicit RecordedSteps(size_t cut = std::numeric_limits<size_t>::max())
	{
		fileSteps.clear();
		cutAt = cut;
		tapeloop::setFileHook(recordStep);
	}
	~RecordedSteps() { tapeloop::setFileHook(nullptr); }
	RecordedSteps(const RecordedSteps &) = delete;
	RecordedSteps &operator=(const RecordedSteps &) = delete;
};

} // namespace

TEST_CASE("tags starting the slots over reach the disk in the older slot first")
{
	TempDirectory dir;
	ReplayWriter writer;
	ReplayCapture capture = captureOf(dir.path(), {sourceOf("a", makeGops(2))});
	capture.tags = {"Goal"};
	const fs::path manifest = writer.write(capture).manifest;
	// The older slot holds tags from before those of the newer one, at the last generation.
	const std::vector<std::string> earlier = {"Corner"};
	const std::vector<std::string> last = {"Foul"};
	{
		File file(manifest, File::Mode::ReadWrite);
		file.writeAt(tapeloop::kTagSlotA, tapeloop::encodeTagSlot(earlier, 5));
		file.writeAt(tapeloop::kTagSlotB, tapeloop::encodeTagSlot(last, std::numeric_limits<uint64_t>::max()));
	}
	REQUIRE(tapeloop::decodeTags(fileBytes(manifest)) == last);

	// A crash right before the second write leaves the last tags, not the earlier ones.
	{
		const RecordedSteps steps(2);
		CHECK_THROWS_AS(writer.writeTags(manifest, std::vector<std::string>{"Save"}), Cut);
	}
	CHECK(tapeloop::decodeTags(fileBytes(manifest)) == last);

	{
		const RecordedSteps steps;
		writer.writeTags(manifest, std::vector<std::string>{"Save"});
	}
	const std::vector<StepAt> expected = {
		{FileStep::Write, tapeloop::kTagSlotA, tapeloop::kTagSlotSize},
		{FileStep::Flush, 0, 0},
		{FileStep::Write, tapeloop::kTagSlotB, tapeloop::kTagSlotSize},
		{FileStep::Flush, 0, 0},
	};
	CHECK(fileSteps == expected);
	CHECK(tapeloop::decodeTags(fileBytes(manifest)) == std::vector<std::string>{"Save"});
}

TEST_CASE("tags are written only into an intact manifest and when they fit")
{
	TempDirectory dir;
	ReplayWriter writer;
	const fs::path manifest = writer.write(captureOf(dir.path(), {sourceOf("a", makeGops(2))})).manifest;
	CHECK_THROWS_AS(writer.writeTags(manifest, std::vector<std::string>(600, "Penalty")), std::length_error);
	CHECK(tapeloop::decodeTags(fileBytes(manifest)).empty());

	const fs::path other = dir.path() / "other.tplp";
	File(other, File::Mode::CreateNew).writeAt(0, std::vector<uint8_t>(20000, 1));
	CHECK_THROWS_AS(writer.writeTags(other, std::vector<std::string>{"Goal"}), std::invalid_argument);
	CHECK(fileBytes(other) == std::vector<uint8_t>(20000, 1));
	CHECK_THROWS_AS(writer.writeTags(dir.path() / "missing.tplp", std::vector<std::string>{"Goal"}),
			std::system_error);
}

#ifndef _WIN32
TEST_CASE("a named pipe in place of a manifest is refused without waiting for a writer")
{
	TempDirectory dir;
	ReplayWriter writer;
	const fs::path manifest = writer.write(captureOf(dir.path(), {sourceOf("a", makeGops(2))})).manifest;
	fs::remove(manifest);
	// The watchdog lets a read that waits for a writer go, so that it fails the test
	// instead of hanging it.
	const tapeloop::test::FifoWatchdog watchdog(manifest);
	CHECK_FALSE(tapeloop::readReplayIndex(manifest));
	CHECK_THROWS_AS(writer.writeTags(manifest, std::vector<std::string>{"Goal"}), std::system_error);
	CHECK_FALSE(watchdog.released());
}
#endif

#ifdef __linux__
TEST_CASE("a lease on a manifest delays a scan and a tag write without failing them")
{
	using tapeloop::test::LeaseHolder;
	TempDirectory dir;
	ReplayWriter writer;
	const fs::path manifest =
		writer.write(captureOf(dir.path() / "Liga 2026-10-09 21-00", {sourceOf("a", makeGops(2))})).manifest;
	{
		LeaseHolder holder(manifest, LeaseHolder::Kind::Write, std::chrono::milliseconds(200));
		if (!holder.held()) {
			SKIP("no lease can be taken here");
		}
		const tapeloop::ReplayScan scan = tapeloop::scanReplays(dir.path());
		CHECK(scan.errors.empty());
		REQUIRE(scan.replays.size() == 1);
		CHECK(scan.replays[0].intact);
		CHECK(holder.letGo());
	}
	{
		LeaseHolder holder(manifest, LeaseHolder::Kind::Read, std::chrono::milliseconds(200));
		REQUIRE(holder.held());
		writer.writeTags(manifest, std::vector<std::string>{"Goal"});
		CHECK(holder.letGo());
	}
	CHECK(tapeloop::decodeTags(fileBytes(manifest)) == std::vector<std::string>{"Goal"});
}
#endif

TEST_CASE("a scan finds every replay of every broadcast")
{
	TempDirectory dir;
	const Gops gops = makeGops(6);
	ReplayWriter writer;
	ReplayCapture tagged = captureOf(dir.path() / "Liga 2026-10-09 21-00", {sourceOf("a", slice(gops, 0, 3))}, "1");
	tagged.tags = {"Goal"};
	const WrittenReplay first = writer.write(tagged);
	const WrittenReplay second =
		writer.write(captureOf(dir.path() / "Liga 2026-10-09 21-00", {sourceOf("a", slice(gops, 2, 6))}, "2"));
	const WrittenReplay third =
		writer.write(captureOf(dir.path() / "Copa 2026-10-10 18-30", {sourceOf("a", gops)}, "1"));
	File(dir.path() / "loose.tplp", File::Mode::CreateNew).close();

	const tapeloop::ReplayScan scan = tapeloop::scanReplays(dir.path());
	CHECK(scan.errors.empty());
	CHECK(scan.removed.empty());
	REQUIRE(scan.replays.size() == 3);
	CHECK(scan.replays[0].manifest == third.manifest);
	CHECK(scan.replays[0].broadcast == "Copa 2026-10-10 18-30");
	CHECK(scan.replays[1].manifest == first.manifest);
	CHECK(scan.replays[1].broadcast == "Liga 2026-10-09 21-00");
	CHECK(scan.replays[1].tags == std::vector<std::string>{"Goal"});
	CHECK(scan.replays[2].manifest == second.manifest);
	CHECK(scan.replays[2].tags.empty());
	for (const tapeloop::FoundReplay &found : scan.replays) {
		CHECK(found.intact);
		CHECK(found.sources == std::vector<tapeloop::ReplaySource>{{"a", "Camera a"}});
		CHECK(found.capturedAtUtc == tagged.capturedAtUtc);
	}
	CHECK(scan.replays[1].id == tagged.id);
	const std::optional<ReplayIndex> index = tapeloop::readReplayIndex(scan.replays[2].manifest);
	REQUIRE(index);
	CHECK(index->sources[0].gops.size() == 4);
}

TEST_CASE("a scan deletes half written manifests and lists damaged ones")
{
	TempDirectory dir;
	const fs::path folder = dir.path() / "Liga 2026-10-09 21-00";
	ReplayWriter writer;
	const WrittenReplay kept = writer.write(captureOf(folder, {sourceOf("a", makeGops(2))}, "kept"));
	const WrittenReplay cut = writer.write(captureOf(folder, {sourceOf("b", makeGops(2))}, "cut"));
	const WrittenReplay orphan = writer.write(captureOf(folder, {sourceOf("c", makeGops(2))}, "orphan"));
	File(folder / "torn.tplp.part", File::Mode::CreateNew).writeAt(0, std::vector<uint8_t>(5000, 7));
	fs::create_directory(folder / "Export");
	File(folder / "Export" / "kept - Camera a.mp4.tapeloop-part", File::Mode::CreateNew).flush();
	File(folder / "Export" / "kept - Camera a.mp4", File::Mode::CreateNew).flush();
	File(folder / "Export" / "kept.tplp.tapeloop-part", File::Mode::CreateNew).flush();
	// Only what an export writes is deleted, not a browser's download in progress.
	File(folder / "Export" / "notes.part", File::Mode::CreateNew).flush();
	File(folder / "Export" / "download.mp4.part", File::Mode::CreateNew).flush();
	fs::resize_file(cut.manifest, fs::file_size(cut.manifest) - 1);
	fs::remove(folder / "data" / "c-000001.tpls");

	const tapeloop::ReplayScan scan = tapeloop::scanReplays(dir.path());
	CHECK(scan.removed == std::vector<fs::path>{folder / "torn.tplp.part",
						    folder / "Export" / "kept - Camera a.mp4.tapeloop-part",
						    folder / "Export" / "kept.tplp.tapeloop-part"});
	CHECK_FALSE(fs::exists(folder / "torn.tplp.part"));
	CHECK(fs::exists(folder / "Export" / "kept - Camera a.mp4"));
	CHECK(fs::exists(folder / "Export" / "notes.part"));
	CHECK(fs::exists(folder / "Export" / "download.mp4.part"));
	REQUIRE(scan.replays.size() == 3);
	CHECK(scan.replays[0].manifest == cut.manifest);
	CHECK_FALSE(scan.replays[0].intact);
	CHECK(scan.replays[0].broadcast == "Liga 2026-10-09 21-00");
	CHECK(scan.replays[0].sources.empty());
	CHECK(scan.replays[1].manifest == kept.manifest);
	CHECK(scan.replays[1].intact);
	CHECK(scan.replays[2].manifest == orphan.manifest);
	CHECK_FALSE(scan.replays[2].intact);
	CHECK(scan.replays[2].sources.empty());
	CHECK(scan.errors.empty());
}

TEST_CASE("a scan lists but deletes nothing through a link in place of a broadcast folder")
{
	TempDirectory dir;
	const fs::path elsewhere = dir.path() / "elsewhere";
	const WrittenReplay written = ReplayWriter().write(captureOf(elsewhere, {sourceOf("a", makeGops(1))}));
	File(elsewhere / "notes.tplp.part", File::Mode::CreateNew).flush();
	fs::create_directory(elsewhere / "Export");
	File(elsewhere / "Export" / "stale.mp4.tapeloop-part", File::Mode::CreateNew).flush();
	fs::create_directory(dir.path() / "base");
	const fs::path folder = dir.path() / "base" / "Liga 2026-10-09 21-00";
	std::error_code error;
	fs::create_directory_symlink(elsewhere, folder, error);
	if (error) {
		SKIP("links to a directory cannot be made here: " << error.message());
	}

	const tapeloop::ReplayScan scan = tapeloop::scanReplays(dir.path() / "base");
	CHECK(scan.removed.empty());
	CHECK(fs::exists(elsewhere / "notes.tplp.part"));
	CHECK(fs::exists(elsewhere / "Export" / "stale.mp4.tapeloop-part"));
	REQUIRE(scan.replays.size() == 1);
	CHECK(scan.replays[0].manifest == folder / written.manifest.filename());
	CHECK(scan.replays[0].broadcast == "Liga 2026-10-09 21-00");
	CHECK(scan.errors.empty());
}

TEST_CASE("a scan leaves alone what a link in place of the Export folder leads to")
{
	TempDirectory dir;
	const fs::path folder = dir.path() / "base" / "Liga 2026-10-09 21-00";
	ReplayWriter().write(captureOf(folder, {sourceOf("a", makeGops(1))}));
	const fs::path elsewhere = dir.path() / "elsewhere";
	fs::create_directory(elsewhere);
	File(elsewhere / "stale.mp4.tapeloop-part", File::Mode::CreateNew).flush();
	std::error_code error;
	fs::create_directory_symlink(elsewhere, folder / "Export", error);
	if (error) {
		SKIP("links to a directory cannot be made here: " << error.message());
	}

	const tapeloop::ReplayScan scan = tapeloop::scanReplays(dir.path() / "base");
	CHECK(scan.removed.empty());
	CHECK(fs::exists(elsewhere / "stale.mp4.tapeloop-part"));
	CHECK(scan.replays.size() == 1);
	CHECK(scan.errors.empty());
}

TEST_CASE("a scan checks the first segment a manifest names")
{
	TempDirectory dir;
	const fs::path folder = dir.path() / "Liga 2026-10-09 21-00";
	ReplayWriter writer;
	const WrittenReplay written = writer.write(captureOf(folder, {sourceOf("a", makeGops(2))}, "zero"));
	std::optional<ReplayIndex> index = readManifest(written.manifest);
	REQUIRE(index);
	for (tapeloop::StoredGop &gop : index->sources.at(0).gops) {
		gop.segment = 0;
	}
	fs::remove(written.manifest);
	File(written.manifest, File::Mode::CreateNew).writeAt(0, tapeloop::encodeManifest(*index, {}));

	const tapeloop::ReplayScan scan = tapeloop::scanReplays(dir.path());
	REQUIRE(scan.replays.size() == 1);
	CHECK_FALSE(scan.replays[0].intact);
}

TEST_CASE("a scan checks a segment a manifest goes back to")
{
	TempDirectory dir;
	const fs::path folder = dir.path() / "Liga 2026-10-09 21-00";
	const WrittenReplay written = ReplayWriter().write(captureOf(folder, {sourceOf("a", makeGops(4))}));
	std::optional<ReplayIndex> index = readManifest(written.manifest);
	REQUIRE(index);
	std::vector<tapeloop::StoredGop> &gops = index->sources.at(0).gops;
	for (size_t g = 1; g < gops.size(); g += 2) {
		gops[g].segment = 2;
	}
	fs::remove(written.manifest);
	File(written.manifest, File::Mode::CreateNew).writeAt(0, tapeloop::encodeManifest(*index, {}));

	CHECK_FALSE(tapeloop::scanReplays(dir.path()).replays.at(0).intact);
	fs::copy_file(folder / "data" / "a-000001.tpls", folder / "data" / "a-000002.tpls");
	CHECK(tapeloop::scanReplays(dir.path()).replays.at(0).intact);
}

TEST_CASE("a scan checks the segments of every source")
{
	TempDirectory dir;
	const fs::path folder = dir.path() / "Liga 2026-10-09 21-00";
	ReplayWriter().write(captureOf(folder, {sourceOf("a", makeGops(2)), sourceOf("b", makeGops(2))}));
	CHECK(tapeloop::scanReplays(dir.path()).replays.at(0).intact);

	fs::remove(folder / "data" / "b-000001.tpls");
	CHECK_FALSE(tapeloop::scanReplays(dir.path()).replays.at(0).intact);
}

TEST_CASE("a scan looks up each segment file once")
{
	// Looked up once per change of segment in each source, a manifest whose GOPs go back
	// and forth between two segments kept the store thread busy for seconds.
	TempDirectory dir;
	const fs::path folder = dir.path() / "Liga 2026-10-09 21-00";
	const WrittenReplay written =
		ReplayWriter().write(captureOf(folder, {sourceOf("a", makeGops(500)), sourceOf("b", makeGops(500))}));
	REQUIRE(segmentsOf(folder) == std::vector<std::string>{"a-000001.tpls", "b-000001.tpls"});
	std::optional<ReplayIndex> index = readManifest(written.manifest);
	REQUIRE(index);
	for (StoredSource &source : index->sources) {
		for (size_t g = 1; g < source.gops.size(); g += 2) {
			source.gops[g].segment = 2;
		}
	}
	fs::remove(written.manifest);
	File(written.manifest, File::Mode::CreateNew).writeAt(0, tapeloop::encodeManifest(*index, {}));
	fs::copy_file(folder / "data" / "a-000001.tpls", folder / "data" / "a-000002.tpls");
	fs::copy_file(folder / "data" / "b-000001.tpls", folder / "data" / "b-000002.tpls");

	const size_t before = tapeloop::segmentLookups();
	CHECK(tapeloop::scanReplays(dir.path()).replays.at(0).intact);
	CHECK(tapeloop::segmentLookups() - before == 4);

	fs::remove(folder / "data" / "b-000002.tpls");
	CHECK_FALSE(tapeloop::scanReplays(dir.path()).replays.at(0).intact);
}

TEST_CASE("each file that holds a replay's GOPs is listed once")
{
	// A scan looks for every file listed, so the list bounds its lookups. Listed once per
	// change of segment in each source, a manifest whose GOPs go back and forth between
	// two segments, or whose sources have keys that give one file name, kept the store
	// thread busy for seconds.
	ReplayIndex index;
	const auto addSource = [&index](std::string key, const std::vector<uint32_t> &segments) {
		StoredSource source;
		source.key = std::move(key);
		for (const uint32_t segment : segments) {
			source.gops.push_back({segment, 1, 0, 0, 0, 0});
		}
		index.sources.push_back(std::move(source));
	};
	std::vector<uint32_t> alternating;
	for (uint32_t g = 0; g < 1000; ++g) {
		alternating.push_back(1 + g % 2);
	}
	addSource("a", alternating);
	// Keys are cut to the longest file name, so these give one.
	const std::string longKey(tapeloop::kMaxFileNameBytes, 'b');
	for (int s = 0; s < 1000; ++s) {
		addSource(longKey + std::to_string(s), {2, 1});
	}
	addSource("c", {1});
	CHECK(tapeloop::segmentFilesOf(index) == std::vector<SegmentFile>{{0, 1}, {0, 2}, {1, 1}, {1, 2}, {1001, 1}});

	ReplayIndex own;
	for (const char *key : {"a", "b"}) {
		StoredSource source;
		source.key = key;
		source.gops.assign(3, {tapeloop::kOwnFile, 1, 0, 0, 0, 0});
		own.sources.push_back(std::move(source));
	}
	CHECK(tapeloop::segmentFilesOf(own) == std::vector<SegmentFile>{{0, tapeloop::kOwnFile}});
}

TEST_CASE("a scan of a base that does not exist finds nothing")
{
	TempDirectory dir;
	const tapeloop::ReplayScan scan = tapeloop::scanReplays(dir.path() / "missing");
	CHECK(scan.replays.empty());
	CHECK(scan.removed.empty());
	CHECK(scan.errors.empty());
	CHECK(tapeloop::scanReplays(dir.path()).replays.empty());
}

TEST_CASE("replay ids are random")
{
	std::set<tapeloop::ReplayId> ids;
	for (int i = 0; i < 100; ++i) {
		ids.insert(tapeloop::newReplayId());
	}
	CHECK(ids.size() == 100);
}

TEST_CASE("long source names are cut to fit the segment header")
{
	TempDirectory dir;
	CaptureSource source = sourceOf("a", makeGops(2));
	source.name = std::string(1023, 'x') + "\xC3\xBA" + std::string(5000, 'y');
	const WrittenReplay written = ReplayWriter().write(captureOf(dir.path(), {source}));
	CHECK(written.index.sources[0].name == std::string(1023, 'x'));
	const auto header = tapeloop::decodeSegmentHeader(fileBytes(dir.path() / "data" / "a-000001.tpls"));
	REQUIRE(header);
	CHECK(header->sourceName == std::string(1023, 'x'));
}
