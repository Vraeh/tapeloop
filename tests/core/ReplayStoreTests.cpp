// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "core/ReplayStore.hpp"

#include "core/FileIo.hpp"

#include "AllocationCounter.hpp"
#include "AudioRecording.hpp"
#include "FakeAudioEncoder.hpp"
#include "HeldFiles.hpp"
#include "StoredReplays.hpp"
#include "StoreStall.hpp"
#include "SyntheticEncoder.hpp"
#include "TempDirectory.hpp"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <limits>
#include <memory>
#include <new>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using namespace std::chrono_literals;
using tapeloop::AudioBlock;
using tapeloop::AudioEncodeStatus;
using tapeloop::AudioRing;
using tapeloop::CaptureSource;
using tapeloop::Clip;
using tapeloop::File;
using tapeloop::Gop;
using tapeloop::KeyedBuffer;
using tapeloop::Nanoseconds;
using tapeloop::ReplayStore;
using tapeloop::SourceBuffer;
using tapeloop::StoreRead;
using tapeloop::StoreResult;
using tapeloop::test::captureOf;
using tapeloop::test::encodeSilence;
using tapeloop::test::FakeAudioEncoder;
using tapeloop::test::fileBytes;
using tapeloop::test::Gops;
using tapeloop::test::HeldRead;
using tapeloop::test::HeldWrites;
using tapeloop::test::kStereo;
using tapeloop::test::makeGops;
using tapeloop::test::readManifest;
using tapeloop::test::Recording;
using tapeloop::test::requireReadsBack;
using tapeloop::test::RingSink;
using tapeloop::test::slice;
using tapeloop::test::sourceOf;
using tapeloop::test::StoreStall;
using tapeloop::test::SyntheticEncoder;
using tapeloop::test::TempDirectory;

namespace fs = std::filesystem;

namespace {

template<typename... Arguments> concept DropsWith = requires(ReplayStore & store, Arguments... arguments)
{
	store.dropWaiting(arguments...);
};

bool waitUntil(const std::function<bool()> &condition)
{
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
	while (!condition()) {
		if (std::chrono::steady_clock::now() >= deadline) {
			return false;
		}
		std::this_thread::sleep_for(std::chrono::milliseconds(1));
	}
	return true;
}

bool waitFor(const std::shared_ptr<const StoreRead> &read)
{
	return waitUntil([&read] { return read->done(); });
}

size_t bytesOf(const Gops &gops)
{
	size_t bytes = 0;
	for (const std::shared_ptr<const Gop> &gop : gops) {
		bytes += gop->byteSize();
	}
	return bytes;
}

using Blocks = std::vector<std::shared_ptr<const AudioBlock>>;

size_t audioBytesOf(const Blocks &blocks)
{
	size_t bytes = 0;
	for (const std::shared_ptr<const AudioBlock> &block : blocks) {
		bytes += block->byteSize();
	}
	return bytes;
}

CaptureSource withAudio(CaptureSource source, Blocks blocks)
{
	source.clip.setAudio(std::move(blocks));
	return source;
}

std::vector<uint64_t> ticketsOf(const std::vector<StoreResult> &results)
{
	std::vector<uint64_t> tickets;
	for (const StoreResult &result : results) {
		tickets.push_back(result.ticket);
	}
	return tickets;
}

// Asks for a capture that holds up the store's jobs once it is written, and returns when
// it does: the jobs asked for next wait.
void stallStore(ReplayStore &store, const StoreStall &stall, const fs::path &folder)
{
	{
		Gops gops = makeGops(2);
		gops.back() = stall.hold(gops.back());
		store.write(captureOf(folder, {sourceOf("a", gops)}, "stalled"));
	}
	stall.waitReached();
}

} // namespace

TEST_CASE("a capture is written in the background and reported once")
{
	TempDirectory dir;
	const Gops gops = makeGops(4);
	ReplayStore store;
	const uint64_t ticket = store.write(captureOf(dir.path() / "Liga", {sourceOf("a", gops)}, "one"));
	CHECK(ticket == 1);
	store.waitUntilIdle();
	CHECK(store.pending() == 0);

	const std::vector<StoreResult> results = store.poll();
	REQUIRE(results.size() == 1);
	const StoreResult &result = results.front();
	CHECK(result.ticket == ticket);
	CHECK(result.kind == StoreResult::Kind::Capture);
	CHECK(result.error.empty());
	REQUIRE(result.written);
	CHECK(result.written->manifest == dir.path() / "Liga" / "one.tplp");
	CHECK(result.written->gopsAppended == 4);
	const std::optional<tapeloop::ReplayIndex> index = readManifest(result.written->manifest);
	REQUIRE(index);
	requireReadsBack(result.written->manifest, index->sources[0], gops);
	CHECK(store.poll().empty());
}

TEST_CASE("jobs run in the order they were asked for")
{
	TempDirectory dir;
	const Gops gops = makeGops(6);
	ReplayStore store;
	const uint64_t first = store.write(captureOf(dir.path() / "Liga", {sourceOf("a", slice(gops, 0, 4))}, "one"));
	const uint64_t second = store.write(captureOf(dir.path() / "Liga", {sourceOf("a", slice(gops, 2, 6))}, "two"));
	const uint64_t tags = store.writeTags(dir.path() / "Liga" / "one.tplp", {"Goal"});
	const uint64_t scan = store.scan(dir.path());
	store.waitUntilIdle();

	const std::vector<StoreResult> results = store.poll();
	REQUIRE(results.size() == 4);
	CHECK(results[0].ticket == first);
	CHECK(results[1].ticket == second);
	REQUIRE(results[1].written);
	CHECK(results[1].written->gopsShared == 2);
	CHECK(results[2].ticket == tags);
	CHECK(results[2].kind == StoreResult::Kind::Tags);
	CHECK(results[2].error.empty());
	CHECK(results[2].manifest == dir.path() / "Liga" / "one.tplp");
	CHECK(results[3].ticket == scan);
	REQUIRE(results[3].scan);
	REQUIRE(results[3].scan->replays.size() == 2);
	CHECK(results[3].scan->replays[0].tags == std::vector<std::string>{"Goal"});
	CHECK(results[3].scan->replays[1].intact);
}

TEST_CASE("a failed job says why and the store goes on")
{
	TempDirectory dir;
	ReplayStore store;
	tapeloop::ReplayCapture empty = captureOf(dir.path(), {sourceOf("a", makeGops(1))});
	empty.sources.front().clip = Clip();
	store.write(std::move(empty));
	store.writeTags(dir.path() / "missing.tplp", {"Goal"});
	store.write(captureOf(dir.path(), {sourceOf("a", makeGops(2))}));
	store.waitUntilIdle();

	const std::vector<StoreResult> results = store.poll();
	REQUIRE(results.size() == 3);
	CHECK(results[0].error == "a replay needs a source with frames");
	CHECK_FALSE(results[0].written);
	CHECK_FALSE(results[1].error.empty());
	CHECK(results[1].manifest == dir.path() / "missing.tplp");
	CHECK(results[2].error.empty());
	CHECK(results[2].written);
}

TEST_CASE("a poll that runs out of memory leaves the finished jobs to the next")
{
	if (!tapeloop::test::kAllocationFailures) {
		SKIP("allocation failures cannot be injected in this configuration");
	}
	TempDirectory dir;
	ReplayStore store;
	const uint64_t capture = store.write(captureOf(dir.path() / "Liga", {sourceOf("a", makeGops(2))}, "one"));
	const uint64_t scan = store.scan(dir.path());
	store.waitUntilIdle();
	// Fails in turn each allocation of a poll, until one gets by without reaching the one
	// that would fail.
	std::vector<StoreResult> results;
	bool failed = true;
	for (size_t skip = 0; failed; ++skip) {
		CAPTURE(skip);
		REQUIRE(skip < 100);
		bool threw = false;
		{
			const tapeloop::test::AllocationFailure failure(skip);
			try {
				results = store.poll();
			} catch (const std::bad_alloc &) {
				threw = true;
			}
			failed = failure.triggered();
		}
		CHECK(threw == failed);
	}
	// A result moved out by a poll that failed would still be there, but empty.
	REQUIRE(results.size() == 2);
	CHECK(results[0].ticket == capture);
	REQUIRE(results[0].written);
	CHECK(results[0].written->manifest == dir.path() / "Liga" / "one.tplp");
	CHECK(results[0].written->index.sources.size() == 1);
	CHECK(results[1].ticket == scan);
	REQUIRE(results[1].scan);
	CHECK(results[1].scan->replays.size() == 1);
	CHECK(store.poll().empty());
}

TEST_CASE("a capture lets go of its GOPs once written")
{
	TempDirectory dir;
	std::vector<std::weak_ptr<const Gop>> held;
	ReplayStore store;
	{
		const Gops gops = makeGops(3);
		for (const std::shared_ptr<const Gop> &gop : gops) {
			held.push_back(gop);
		}
		store.write(captureOf(dir.path(), {sourceOf("a", gops)}));
	}
	store.waitUntilIdle();
	for (const std::weak_ptr<const Gop> &gop : held) {
		CHECK(gop.expired());
	}
	CHECK(store.poll().size() == 1);
}

TEST_CASE("a capture's files are set before it lets go of its GOPs")
{
	TempDirectory dir;
	const auto files = std::make_shared<tapeloop::ReplayFiles>();
	// 1 once the store has let go of the capture's last GOP, 2 when its files were set by
	// then.
	std::atomic<int> freed{0};
	const Gops gops = makeGops(3);
	ReplayStore store;
	{
		Gops captured = gops;
		captured.back() = std::shared_ptr<const Gop>(gops.back().get(), [&files, &freed](const Gop *) {
			freed = files->get() ? 2 : 1;
		});
		store.write(captureOf(dir.path(), {sourceOf("a", captured)}), files);
	}
	store.waitUntilIdle();
	CHECK(freed == 2);

	const std::vector<StoreResult> results = store.poll();
	REQUIRE(results.size() == 1);
	REQUIRE(results[0].written);
	const std::shared_ptr<const tapeloop::ReplayFiles::Files> set = files->get();
	REQUIRE(set);
	CHECK(set->manifest == results[0].written->manifest);
	REQUIRE(set->index);
	REQUIRE(set->index->sources.size() == 1);
	requireReadsBack(set->manifest, set->index->sources[0], gops);
}

TEST_CASE("the oldest captures waiting to be written are dropped first")
{
	TempDirectory dir;
	ReplayStore store;
	StoreStall stall;
	stallStore(store, stall, dir.path());

	std::vector<std::weak_ptr<const Gop>> held;
	size_t each = 0;
	const auto capture = [&](int64_t firstFrame, const std::string &stem) {
		const Gops gops = makeGops(3, firstFrame);
		held.push_back(gops.front());
		each = bytesOf(gops);
		return store.write(captureOf(dir.path(), {sourceOf("a", gops)}, stem));
	};
	const uint64_t one = capture(100, "one");
	const uint64_t tags = store.writeTags(dir.path() / "stalled.tplp", {"Goal"});
	const uint64_t two = capture(200, "two");
	const uint64_t three = capture(300, "three");
	const uint64_t moreTags = store.writeTags(dir.path() / "stalled.tplp", {"Goal", "Foul"});
	CHECK(store.pending() == 6);

	// What the newest holds counts for nothing, as it stays, whatever was asked for since.
	CHECK(store.dropWaiting(2 * each, {}, nullptr) == 0);
	CHECK(store.pending() == 6);

	CHECK(store.dropWaiting(2 * each - 1, {}, nullptr) == 1);
	CHECK(store.pending() == 5);
	CHECK(held[0].expired());
	CHECK_FALSE(held[1].expired());
	CHECK(store.dropWaiting(each, {}, nullptr) == 0);

	// The tag edit between them stays.
	CHECK(store.dropWaiting(each - 1, {}, nullptr) == 1);
	CHECK(store.pending() == 4);
	CHECK(held[1].expired());
	CHECK_FALSE(held[2].expired());
	const std::vector<StoreResult> dropped = store.poll();
	REQUIRE(dropped.size() == 2);
	CHECK(dropped[0].ticket == one);
	CHECK(dropped[1].ticket == two);
	for (const StoreResult &result : dropped) {
		CHECK(result.kind == StoreResult::Kind::Capture);
		CHECK(result.error == ReplayStore::kDropped);
		CHECK_FALSE(result.written);
	}

	// The capture being written and the newest one stay, however little room is left.
	CHECK(store.dropWaiting(0, {}, nullptr) == 0);
	CHECK(store.poll().empty());

	stall.release();
	store.waitUntilIdle();
	CHECK(store.pending() == 0);
	CHECK(held[2].expired());
	const std::vector<StoreResult> results = store.poll();
	REQUIRE(results.size() == 4);
	CHECK(results[0].ticket == 1);
	CHECK(results[0].written);
	CHECK(results[1].ticket == tags);
	CHECK(results[1].error.empty());
	CHECK(results[2].ticket == three);
	CHECK(results[2].written);
	CHECK(results[3].ticket == moreTags);
	CHECK(results[3].error.empty());
	CHECK(fs::exists(dir.path() / "stalled.tplp"));
	CHECK_FALSE(fs::exists(dir.path() / "one.tplp"));
	CHECK_FALSE(fs::exists(dir.path() / "two.tplp"));
	CHECK(fs::exists(dir.path() / "three.tplp"));
}

TEST_CASE("a capture waiting to be written counts for what its buffer no longer holds")
{
	TempDirectory dir;
	SyntheticEncoder encoder({});
	tapeloop::SourceBufferConfig config;
	config.window = 1h;
	config.maxBytes = std::numeric_limits<size_t>::max();
	config.frameDuration = encoder.frameDuration();
	SourceBuffer buffer(config);
	for (int i = 0; i < 75; ++i) {
		buffer.push(encoder.next());
	}
	ReplayStore store;
	StoreStall stall;
	stallStore(store, stall, dir.path());

	// Two sealed GOPs and a copy of the one being built, shared by both captures.
	const Clip clip = buffer.clip(Nanoseconds::min(), Nanoseconds::max());
	REQUIRE(clip.gops().size() == 3);
	const Gops gops(clip.gops().begin(), clip.gops().end());
	const uint64_t one = store.write(captureOf(dir.path(), {{"a", "Camera a", clip}}, "one"));
	const uint64_t two = store.write(captureOf(dir.path(), {{"a", "Camera a", clip}}, "two"));
	store.write(captureOf(dir.path(), {sourceOf("c", makeGops(2, 5000))}, "newest"));

	std::vector<KeyedBuffer> buffers{{"a", &buffer}};
	size_t counted = bytesOf(gops);
	SECTION("with its buffer")
	{
		counted = gops.back()->byteSize();
	}
	SECTION("with the GOP being built dropped by its buffer")
	{
		tapeloop::EncodedPacket late = encoder.next();
		REQUIRE_FALSE(late.keyframe);
		late.time += tapeloop::kMaxOpenGop;
		buffer.push(late);
		REQUIRE(buffer.stats().droppedOpenGops == 1);
		counted = gops.back()->byteSize();
	}
	SECTION("with its buffer emptied by age")
	{
		buffer.expire(clip.out() + config.window + 1s);
		REQUIRE(buffer.stats().gopCount == 0);
	}
	SECTION("with its buffer cleared")
	{
		buffer.clear();
	}
	SECTION("with the buffer of another source")
	{
		buffers.front().key = "b";
	}
	SECTION("with no buffer")
	{
		buffers.clear();
	}
	CHECK(store.dropWaiting(counted, buffers, nullptr) == 0);
	// Neither of the two frees anything without the other, so both go.
	CHECK(store.dropWaiting(counted - 1, buffers, nullptr) == 2);
	CHECK(ticketsOf(store.poll()) == std::vector<uint64_t>{one, two});
}

TEST_CASE("a capture waiting to be written counts for the audio its ring no longer holds")
{
	TempDirectory dir;
	const Gops gops = makeGops(24);
	Recording recording(0ns);
	recording.recordUntil(2s);
	ReplayStore store;
	StoreStall stall;
	stallStore(store, stall, dir.path());

	// Three full blocks and a copy of the one being filled, shared by the sources of both
	// captures. The newest one keeps the GOPs in memory, so only the audio counts.
	const Blocks blocks = recording.blocks();
	REQUIRE(blocks.size() == 4);
	const auto capture = [&](const std::string &stem) {
		return store.write(captureOf(
			dir.path(), {withAudio(sourceOf("a", gops), blocks), withAudio(sourceOf("b", gops), blocks)},
			stem));
	};
	const uint64_t one = capture("one");
	const uint64_t two = capture("two");
	store.write(captureOf(dir.path(), {sourceOf("a", gops)}, "newest"));

	AudioRing other;
	const AudioRing *ring = &recording.ring();
	size_t counted = audioBytesOf(blocks);
	SECTION("with its ring")
	{
		counted = blocks[3]->byteSize();
	}
	SECTION("with the oldest let go of by its ring")
	{
		recording.ring().evict(blocks[1]->packets()[2].time, 1h);
		REQUIRE(recording.ring().holds(*blocks[1]));
		counted = blocks[0]->byteSize() + blocks[3]->byteSize();
	}
	SECTION("with one cut short in its ring by another run")
	{
		FakeAudioEncoder encoder;
		REQUIRE(encoder.start(kStereo, blocks[2]->packets()[2].time) == AudioEncodeStatus::Ok);
		recording.ring().startRun(encoder.run());
		REQUIRE(recording.ring().holds(*blocks[1]));
		counted = blocks[2]->byteSize() + blocks[3]->byteSize();
	}
	SECTION("with its ring cleared")
	{
		recording.ring().clear();
	}
	SECTION("with another ring")
	{
		ring = &other;
	}
	SECTION("with no ring")
	{
		ring = nullptr;
	}
	CHECK(store.dropWaiting(counted, {}, ring) == 0);
	// Neither of the two frees anything without the other, so both go.
	CHECK(store.dropWaiting(counted - 1, {}, ring) == 2);
	CHECK(ticketsOf(store.poll()) == std::vector<uint64_t>{one, two});
}

TEST_CASE("captures are not dropped without naming the ring of their audio")
{
	// Left out, the blocks that the ring still holds would count as freed.
	STATIC_REQUIRE(DropsWith<size_t, std::span<const KeyedBuffer>, const AudioRing *>);
	STATIC_REQUIRE_FALSE(DropsWith<size_t, std::span<const KeyedBuffer>>);
	STATIC_REQUIRE_FALSE(DropsWith<size_t, std::span<const KeyedBuffer>, std::span<const uint64_t>>);
}

TEST_CASE("audio counts once, and for nothing while a capture that stays holds it")
{
	TempDirectory dir;
	const Gops gops = makeGops(48);
	Recording recording(0ns);
	recording.recordUntil(4s);
	const Blocks blocks = recording.blocks();
	REQUIRE(blocks.size() > 6);
	const size_t each = blocks[0]->byteSize();
	REQUIRE(audioBytesOf({blocks.begin(), blocks.begin() + 6}) == 6 * each);
	ReplayStore store;
	StoreStall stall;
	stallStore(store, stall, dir.path());

	// The newest one has the GOPs of all of them, so only the audio counts.
	const auto capture = [&](const std::string &stem, const Blocks &audio) {
		return store.write(captureOf(
			dir.path(), {withAudio(sourceOf("a", gops), audio), withAudio(sourceOf("b", gops), audio)},
			stem));
	};
	const std::vector<uint64_t> kept{capture("kept", {blocks[0]})};
	const uint64_t oldest = capture("oldest", {blocks[0], blocks[1]});
	const uint64_t middle = capture("middle", {blocks[2], blocks[3]});
	const uint64_t last = capture("last", {blocks[4], blocks[5]});
	capture("newest", {blocks[2]});

	// The oldest two free a block each and the last one two, so it is enough by itself. If
	// any other block counted it would not be, and it would stay in place of those two.
	CHECK(store.dropWaiting(4 * each, {}, nullptr, kept) == 0);
	CHECK(store.dropWaiting(2 * each, {}, nullptr, kept) == 1);
	CHECK(ticketsOf(store.poll()) == std::vector<uint64_t>{last});
	CHECK(store.dropWaiting(0, {}, nullptr, kept) == 2);
	CHECK(ticketsOf(store.poll()) == std::vector<uint64_t>{oldest, middle});
}

TEST_CASE("the capture that goes is chosen by its audio too, and lets go of it at once")
{
	TempDirectory dir;
	const Gops gops = makeGops(30);
	ReplayStore store;
	StoreStall stall;
	stallStore(store, stall, dir.path());

	store.write(captureOf(dir.path(), {sourceOf("a", slice(gops, 24, 28))}, "silent"));
	uint64_t loud = 0;
	size_t audio = 0;
	std::vector<std::weak_ptr<const AudioBlock>> held;
	{
		Recording recording(0ns);
		recording.recordUntil(2s);
		const Blocks blocks = recording.blocks();
		audio = audioBytesOf(blocks);
		held.assign(blocks.begin(), blocks.end());
		loud = store.write(
			captureOf(dir.path(), {withAudio(sourceOf("a", slice(gops, 0, 24)), blocks)}, "loud"));
	}
	store.write(captureOf(dir.path(), {sourceOf("a", slice(gops, 0, 24))}, "newest"));

	// Its GOPs stay with the newest, so without its audio it would seem to free nothing.
	const size_t silent = bytesOf(slice(gops, 24, 28));
	REQUIRE(audio > silent);
	CHECK(store.dropWaiting(silent + audio, {}, nullptr) == 0);
	for (const std::weak_ptr<const AudioBlock> &block : held) {
		CHECK_FALSE(block.expired());
	}
	CHECK(store.dropWaiting(silent, {}, nullptr) == 1);
	CHECK(ticketsOf(store.poll()) == std::vector<uint64_t>{loud});
	for (const std::weak_ptr<const AudioBlock> &block : held) {
		CHECK(block.expired());
	}
	CHECK(store.dropWaiting(silent, {}, nullptr) == 0);
}

TEST_CASE("a capture is not dropped for GOPs another keeps in memory")
{
	TempDirectory dir;
	const Gops gops = makeGops(10);
	const size_t each = gops[1]->byteSize();
	ReplayStore store;
	StoreStall stall;
	stallStore(store, stall, dir.path());

	SECTION("the newest")
	{
		// Captures a moment apart whose buffer is gone: nine GOPs in memory, of which
		// the older one holds a single one by itself.
		const uint64_t older = store.write(captureOf(dir.path(), {sourceOf("a", slice(gops, 0, 8))}, "older"));
		store.write(captureOf(dir.path(), {sourceOf("a", slice(gops, 1, 9))}, "newest"));
		CHECK(store.dropWaiting(gops[0]->byteSize(), {}, nullptr) == 0);
		CHECK(store.dropWaiting(gops[0]->byteSize() - 1, {}, nullptr) == 1);
		CHECK(ticketsOf(store.poll()) == std::vector<uint64_t>{older});
	}
	SECTION("the newest, all of them")
	{
		store.write(captureOf(dir.path(), {sourceOf("a", slice(gops, 1, 8))}, "older"));
		store.write(captureOf(dir.path(), {sourceOf("a", slice(gops, 1, 9))}, "newest"));
		CHECK(store.dropWaiting(0, {}, nullptr) == 0);
		CHECK(store.poll().empty());
	}
	SECTION("one after it that may be dropped too")
	{
		const uint64_t older = store.write(captureOf(dir.path(), {sourceOf("a", slice(gops, 1, 3))}, "older"));
		const uint64_t longer =
			store.write(captureOf(dir.path(), {sourceOf("a", slice(gops, 1, 4))}, "longer"));
		store.write(captureOf(dir.path(), {sourceOf("a", slice(gops, 5, 7))}, "newest"));
		CHECK(store.dropWaiting(3 * each, {}, nullptr) == 0);
		// Only the longer one frees anything, and with it gone the older one is what
		// keeps the rest.
		CHECK(store.dropWaiting(3 * each - 1, {}, nullptr) == 1);
		CHECK(ticketsOf(store.poll()) == std::vector<uint64_t>{longer});
		CHECK(store.dropWaiting(2 * each - 1, {}, nullptr) == 1);
		CHECK(ticketsOf(store.poll()) == std::vector<uint64_t>{older});
	}
}

TEST_CASE("one capture goes when what it frees is just enough")
{
	TempDirectory dir;
	const Gops gops = makeGops(6);
	const size_t each = gops[1]->byteSize();
	ReplayStore store;
	StoreStall stall;
	stallStore(store, stall, dir.path());

	const auto capture = [&](size_t from, size_t to) {
		return store.write(captureOf(dir.path(), {sourceOf("a", slice(gops, from, to))}, std::to_string(from)));
	};
	const uint64_t small = capture(0, 1);
	capture(1, 4);
	capture(4, 6);
	CHECK(store.dropWaiting(3 * each, {}, nullptr) == 1);
	CHECK(ticketsOf(store.poll()) == std::vector<uint64_t>{small});
}

TEST_CASE("the captures that still fit stay when dropping one is not enough")
{
	TempDirectory dir;
	const Gops gops = makeGops(12);
	const size_t each = gops[1]->byteSize();
	ReplayStore store;
	StoreStall stall;
	stallStore(store, stall, dir.path());

	const auto capture = [&](size_t from, size_t to) {
		return store.write(captureOf(dir.path(), {sourceOf("a", slice(gops, from, to))}, std::to_string(from)));
	};
	capture(0, 1);
	const uint64_t two = capture(1, 4);
	const uint64_t three = capture(4, 7);
	capture(7, 10);
	capture(10, 12);
	// Of the three alike the newest stays, and beside it there is room for the oldest.
	CHECK(store.dropWaiting(4 * each, {}, nullptr) == 2);
	CHECK(ticketsOf(store.poll()) == std::vector<uint64_t>{two, three});
	CHECK(store.dropWaiting(4 * each, {}, nullptr) == 0);
}

TEST_CASE("captures cut from a buffer are dropped by what each frees, however much they share")
{
	std::vector<int> seconds;
	std::vector<int> expected;
	SECTION("close together before one that is enough")
	{
		seconds = {0, 3, 6, 9, 40, 80};
		expected = {40};
	}
	SECTION("close together where some would do as well as one that is enough")
	{
		seconds = {0, 3, 6, 9, 40, 74};
		expected = {40};
	}
	SECTION("close together where neither is enough")
	{
		seconds = {0, 10, 100, 103, 200};
		expected = {100, 103};
	}
	SECTION("close together all along")
	{
		seconds = {0, 3, 6, 9, 12};
	}

	SyntheticEncoder::Config frames;
	frames.frameTimebase = {1, 10};
	frames.gopLength = 10;
	SyntheticEncoder encoder(frames);
	constexpr int64_t kLength = 60;
	tapeloop::SourceBufferConfig config;
	config.window = std::chrono::seconds(kLength);
	config.maxBytes = std::numeric_limits<size_t>::max();
	config.frameDuration = encoder.frameDuration();
	SourceBuffer buffer(config);
	const std::vector<KeyedBuffer> buffers{{"a", &buffer}};
	const size_t bound = static_cast<size_t>(kLength / 4) * (frames.keyframeSize + 9 * frames.frameSize);

	TempDirectory dir;
	ReplayStore store;
	StoreStall stall;
	// Holds up the first capture in the middle of its write.
	auto files = std::make_shared<tapeloop::ReplayFiles>();
	files->set({}, stall.hold(std::make_shared<const tapeloop::ReplayIndex>()));

	std::vector<uint64_t> tickets;
	std::vector<std::vector<std::weak_ptr<const Gop>>> held;
	std::vector<uint64_t> dropped;
	for (const int second : seconds) {
		// Never as a GOP ends, so each clip has its own copy of the one being built.
		while (encoder.nextFrame() < (kLength + second) * frames.gopLength + 4) {
			buffer.push(encoder.next());
		}
		{
			const Clip clip = buffer.clip(Nanoseconds::min(), Nanoseconds::max());
			held.emplace_back(clip.gops().begin(), clip.gops().end());
			tickets.push_back(store.write(
				captureOf(dir.path(), {{"a", "Camera a", clip}}, std::to_string(second)), files));
		}
		if (files) {
			stall.waitReached();
			files.reset();
		}
		store.dropWaiting(bound, buffers, nullptr);
		for (const uint64_t ticket : ticketsOf(store.poll())) {
			dropped.push_back(ticket);
		}

		// What the captures between the first and the newest keep in memory by themselves.
		std::set<std::shared_ptr<const Gop>> others;
		for (size_t i = 1; i + 1 < held.size(); ++i) {
			for (const std::weak_ptr<const Gop> &gop : held[i]) {
				if (std::shared_ptr<const Gop> alive = gop.lock(); alive && !buffer.holds(*alive)) {
					others.insert(std::move(alive));
				}
			}
		}
		for (const auto &staying : {held.front(), held.back()}) {
			for (const std::weak_ptr<const Gop> &gop : staying) {
				others.erase(gop.lock());
			}
		}
		CHECK(bytesOf({others.begin(), others.end()}) <= bound);
	}
	std::vector<int> lost;
	for (const uint64_t ticket : dropped) {
		const auto found = std::find(tickets.begin(), tickets.end(), ticket);
		REQUIRE(found != tickets.end());
		lost.push_back(seconds[static_cast<size_t>(found - tickets.begin())]);
	}
	CHECK(lost == expected);
}

TEST_CASE("a buffer takes packets while the store looks for what it holds")
{
	SyntheticEncoder encoder({});
	tapeloop::SourceBufferConfig config;
	config.window = 2s;
	config.maxBytes = std::numeric_limits<size_t>::max();
	config.frameDuration = encoder.frameDuration();
	SourceBuffer buffer(config);
	for (int i = 0; i < 75; ++i) {
		buffer.push(encoder.next());
	}
	TempDirectory dir;
	ReplayStore store;
	StoreStall stall;
	stallStore(store, stall, dir.path());
	const Clip clip = buffer.clip(Nanoseconds::min(), Nanoseconds::max());
	store.write(captureOf(dir.path(), {{"a", "Camera a", clip}}, "older"));
	store.write(captureOf(dir.path(), {sourceOf("b", makeGops(2, 5000))}, "newest"));

	const std::vector<KeyedBuffer> buffers{{"a", &buffer}};
	std::atomic<bool> done{false};
	std::thread encoding([&] {
		while (!done) {
			buffer.push(encoder.next());
		}
	});
	size_t dropped = 0;
	for (int i = 0; i < 200; ++i) {
		dropped += store.dropWaiting(std::numeric_limits<size_t>::max(), buffers, nullptr);
	}
	done = true;
	encoding.join();
	CHECK(dropped == 0);
}

TEST_CASE("a ring takes audio while the store looks for what it holds")
{
	Recording recording(0ns);
	recording.recordUntil(2s);
	AudioRing &ring = recording.ring();
	TempDirectory dir;
	ReplayStore store;
	StoreStall stall;
	stallStore(store, stall, dir.path());
	const Gops gops = makeGops(24);
	store.write(captureOf(dir.path(), {recording.addedTo(sourceOf("a", gops))}, "older"));
	store.write(captureOf(dir.path(), {sourceOf("b", gops)}, "newest"));

	FakeAudioEncoder encoder;
	REQUIRE(encoder.start(kStereo, 2s) == AudioEncodeStatus::Ok);
	ring.startRun(encoder.run());
	std::atomic<bool> done{false};
	std::thread encoding([&] {
		RingSink sink(ring);
		while (!done) {
			encodeSilence(encoder, 1024, sink);
			ring.evict(std::nullopt, ring.stats().newestTime);
		}
	});
	size_t dropped = 0;
	for (int i = 0; i < 200; ++i) {
		dropped += store.dropWaiting(std::numeric_limits<size_t>::max(), {}, &ring);
	}
	done = true;
	encoding.join();
	CHECK(dropped == 0);
}

TEST_CASE("a capture asked to be kept is never dropped")
{
	TempDirectory dir;
	const Gops gops = makeGops(8);
	ReplayStore store;
	StoreStall stall;
	stallStore(store, stall, dir.path());

	const uint64_t kept = store.write(captureOf(dir.path(), {sourceOf("a", slice(gops, 0, 3))}, "kept"));
	const uint64_t other = store.write(captureOf(dir.path(), {sourceOf("a", slice(gops, 2, 5))}, "other"));
	store.write(captureOf(dir.path(), {sourceOf("a", slice(gops, 6, 8))}, "newest"));

	// What it holds counts for nothing, the GOP it shares included.
	const std::vector<uint64_t> keep{kept};
	const size_t counted = bytesOf(slice(gops, 3, 5));
	CHECK(store.dropWaiting(counted, {}, nullptr, keep) == 0);
	CHECK(store.dropWaiting(counted - 1, {}, nullptr, keep) == 1);
	CHECK(ticketsOf(store.poll()) == std::vector<uint64_t>{other});
	CHECK(store.dropWaiting(0, {}, nullptr, keep) == 0);
	CHECK(store.dropWaiting(0, {}, nullptr) == 1);
	CHECK(ticketsOf(store.poll()) == std::vector<uint64_t>{kept});
}

TEST_CASE("the capture being written keeps its GOPs in memory")
{
	TempDirectory dir;
	const Gops gops = makeGops(8);
	ReplayStore store;
	StoreStall stall;
	// The store lets go of the index these files had when it sets them, which stops it in
	// the middle of the write.
	const auto files = std::make_shared<tapeloop::ReplayFiles>();
	files->set({}, stall.hold(std::make_shared<const tapeloop::ReplayIndex>()));
	store.write(captureOf(dir.path(), {sourceOf("a", slice(gops, 0, 4))}, "written"), files);
	stall.waitReached();

	const uint64_t waiting = store.write(captureOf(dir.path(), {sourceOf("a", slice(gops, 1, 5))}, "waiting"));
	store.write(captureOf(dir.path(), {sourceOf("a", slice(gops, 6, 8))}, "newest"));
	CHECK(store.pending() == 3);
	CHECK(store.dropWaiting(gops[4]->byteSize(), {}, nullptr) == 0);
	CHECK(store.dropWaiting(gops[4]->byteSize() - 1, {}, nullptr) == 1);
	CHECK(ticketsOf(store.poll()) == std::vector<uint64_t>{waiting});
	CHECK(store.dropWaiting(0, {}, nullptr) == 0);

	stall.release();
	store.waitUntilIdle();
	CHECK(store.pending() == 0);
	const std::vector<StoreResult> results = store.poll();
	REQUIRE(results.size() == 2);
	CHECK(results[0].written);
	CHECK(results[1].written);
}

TEST_CASE("closing the store finishes the captures still asked for")
{
	TempDirectory dir;
	const Gops gops = makeGops(8);
	{
		ReplayStore store;
		for (size_t i = 0; i < 8; ++i) {
			store.write(captureOf(dir.path(), {sourceOf("a", slice(gops, 0, i + 1))}, std::to_string(i)));
		}
		store.writeTags(dir.path() / "7.tplp", {"Last"});
		store.scan(dir.path());
	}
	for (size_t i = 0; i < 8; ++i) {
		const fs::path manifest = dir.path() / (std::to_string(i) + ".tplp");
		const std::optional<tapeloop::ReplayIndex> index = readManifest(manifest);
		REQUIRE(index);
		requireReadsBack(manifest, index->sources[0], slice(gops, 0, i + 1));
	}
	CHECK(tapeloop::decodeTags(fileBytes(dir.path() / "7.tplp")) == std::vector<std::string>{"Last"});
}

TEST_CASE("the store takes jobs and gives results from other threads")
{
	TempDirectory dir;
	const Gops gops = makeGops(4);
	ReplayStore store;
	std::atomic<bool> done{false};
	std::thread capturing([&] {
		for (int i = 0; i < 20; ++i) {
			store.write(captureOf(dir.path(), {sourceOf("a", gops)}, "replay"));
		}
		done = true;
	});
	size_t results = 0;
	while (!done || store.pending() != 0) {
		for (const StoreResult &result : store.poll()) {
			CHECK(result.error.empty());
			++results;
		}
		std::this_thread::yield();
	}
	capturing.join();
	store.waitUntilIdle();
	results += store.poll().size();
	CHECK(results == 20);
	CHECK(fs::exists(dir.path() / "replay (20).tplp"));
}

TEST_CASE("the store reads an index and looks for a file")
{
	TempDirectory dir;
	const Gops gops = makeGops(4);
	ReplayStore store;
	store.write(captureOf(dir.path(), {sourceOf("a", gops)}, "one"));
	store.waitUntilIdle();
	const fs::path manifest = dir.path() / "one.tplp";

	const std::shared_ptr<const StoreRead> index = store.readIndex(manifest);
	REQUIRE(waitFor(index));
	REQUIRE(index->index());
	CHECK(index->index()->sources.size() == 1);
	requireReadsBack(manifest, index->index()->sources[0], gops);

	const std::shared_ptr<const StoreRead> noReplay = store.readIndex(dir.path() / "none.tplp");
	const std::shared_ptr<const StoreRead> there = store.lookFor(manifest);
	const std::shared_ptr<const StoreRead> missing = store.lookFor(dir.path() / "none.mov");
	REQUIRE(waitFor(noReplay));
	REQUIRE(waitFor(there));
	REQUIRE(waitFor(missing));
	CHECK_FALSE(noReplay->index());
	CHECK(there->found());
	CHECK_FALSE(missing->found());

	// The count follows the read it counts.
	while (store.readsDone() < 4) {
		std::this_thread::yield();
	}
	CHECK(store.readsDone() == 4);
	// None of them is a job.
	CHECK(store.poll().size() == 1);
}

TEST_CASE("the store gives no index for a replay whose GOPs are gone")
{
	TempDirectory dir;
	const Gops gops = makeGops(4);
	ReplayStore store;
	store.write(captureOf(dir.path(), {sourceOf("a", gops), sourceOf("b", gops)}, "one"));
	store.waitUntilIdle();
	const fs::path manifest = dir.path() / "one.tplp";
	const std::shared_ptr<const StoreRead> whole = store.readIndex(manifest);
	REQUIRE(waitFor(whole));
	CHECK(whole->index());

	// One source's file is enough for a scan to call the replay damaged.
	REQUIRE(fs::remove(dir.path() / "data" / "b-000001.tpls"));
	const std::shared_ptr<const StoreRead> partial = store.readIndex(manifest);
	REQUIRE(waitFor(partial));
	CHECK_FALSE(partial->index());
}

TEST_CASE("a read waits for no capture or tag edit")
{
	TempDirectory dir;
	const Gops gops = makeGops(4);
	ReplayStore store;
	store.write(captureOf(dir.path(), {sourceOf("a", gops)}, "one"));
	store.waitUntilIdle();
	const fs::path one = dir.path() / "one.tplp";

	const HeldWrites writes;
	store.write(captureOf(dir.path(), {sourceOf("a", gops)}, "two"));
	store.writeTags(one, {"Goal"});
	const std::shared_ptr<const StoreRead> index = store.readIndex(one);
	const std::shared_ptr<const StoreRead> look = store.lookFor(one);
	REQUIRE(waitFor(index));
	CHECK(index->index());
	REQUIRE(waitFor(look));
	CHECK(look->found());
	CHECK(store.pending() == 2);
}

TEST_CASE("a capture and a tag edit wait for no read")
{
	TempDirectory dir;
	const Gops gops = makeGops(4);
	ReplayStore store;
	store.write(captureOf(dir.path(), {sourceOf("a", gops)}, "one"));
	store.waitUntilIdle();
	const fs::path one = dir.path() / "one.tplp";

	const HeldRead held(one);
	const std::shared_ptr<const StoreRead> index = store.readIndex(one);
	REQUIRE(HeldRead::waitAsked());
	store.write(captureOf(dir.path(), {sourceOf("a", gops)}, "two"));
	store.writeTags(one, {"Goal"});
	CHECK(waitUntil([&store] { return store.pending() == 0; }));
	CHECK_FALSE(index->done());
	CHECK_FALSE(index->index());
	HeldRead::letGo();
	REQUIRE(waitFor(index));
	CHECK(index->index());
}

TEST_CASE("a read does not wait for a scan under way")
{
	TempDirectory dir;
	const fs::path broadcast = dir.path() / "Liga";
	const Gops gops = makeGops(4);
	ReplayStore store;
	store.write(captureOf(broadcast, {sourceOf("a", gops)}, "one"));
	store.write(captureOf(broadcast, {sourceOf("a", gops)}, "two"));
	store.waitUntilIdle();
	store.poll();

	const HeldRead held(broadcast / "one.tplp");
	store.scan(dir.path());
	REQUIRE(HeldRead::waitAsked());
	const std::shared_ptr<const StoreRead> index = store.readIndex(broadcast / "two.tplp");
	REQUIRE(waitFor(index));
	CHECK(index->index());
	CHECK(store.pending() == 1);
	HeldRead::letGo();
	store.waitUntilIdle();
	const std::vector<StoreResult> results = store.poll();
	REQUIRE(results.size() == 1);
	REQUIRE(results.front().scan);
	CHECK(results.front().scan->replays.size() == 2);
}

TEST_CASE("an index is read ahead of the looks waiting")
{
	TempDirectory dir;
	const Gops gops = makeGops(4);
	ReplayStore store;
	store.write(captureOf(dir.path(), {sourceOf("a", gops)}, "one"));
	store.write(captureOf(dir.path(), {sourceOf("a", gops)}, "two"));
	store.waitUntilIdle();

	const HeldRead held(dir.path() / "one.tplp");
	const std::shared_ptr<const StoreRead> first = store.readIndex(dir.path() / "one.tplp");
	REQUIRE(HeldRead::waitAsked());
	const std::shared_ptr<const StoreRead> look = store.lookFor(dir.path() / "one.tplp");
	const std::shared_ptr<const StoreRead> second = store.readIndex(dir.path() / "two.tplp");
	HeldRead::holdInstead(dir.path() / "two.tplp");
	REQUIRE(HeldRead::waitAsked());
	CHECK(first->done());
	CHECK_FALSE(look->done());
	HeldRead::letGo();
	REQUIRE(waitFor(look));
	CHECK(second->index());
	CHECK(look->found());
}

TEST_CASE("a replay being read keeps no job from its files")
{
	TempDirectory dir;
	const fs::path broadcast = dir.path() / "Liga";
	const Gops gops = makeGops(6);
	ReplayStore store;
	store.write(captureOf(broadcast, {sourceOf("a", slice(gops, 0, 4))}, "one"));
	store.waitUntilIdle();
	store.poll();
	const fs::path manifest = broadcast / "one.tplp";

	const File index(manifest, File::Mode::ReadOnly);
	const File footage(broadcast / "data" / "a-000001.tpls", File::Mode::ReadOnly);
	store.writeTags(manifest, {"Goal"});
	// The same name again, and the segment open here takes its new GOPs.
	store.write(captureOf(broadcast, {sourceOf("a", slice(gops, 2, 6))}, "one"));
	store.scan(dir.path());
	store.waitUntilIdle();
	const std::vector<StoreResult> results = store.poll();
	REQUIRE(results.size() == 3);
	for (const StoreResult &result : results) {
		CHECK(result.error.empty());
	}
	REQUIRE(results[1].written);
	CHECK(results[1].written->gopsShared == 2);
	REQUIRE(results[2].scan);
	CHECK(results[2].scan->replays.size() == 2);
}

TEST_CASE("a read nobody waits for any more is not made")
{
	TempDirectory dir;
	const Gops gops = makeGops(4);
	ReplayStore store;
	store.write(captureOf(dir.path(), {sourceOf("a", gops)}, "one"));
	store.waitUntilIdle();
	const fs::path manifest = dir.path() / "one.tplp";
	const HeldRead held(manifest);
	const std::shared_ptr<const StoreRead> running = store.readIndex(manifest);
	REQUIRE(HeldRead::waitAsked());
	store.readIndex(manifest);
	store.lookFor(manifest);
	const std::shared_ptr<const StoreRead> last = store.lookFor(manifest);
	HeldRead::letGo();
	REQUIRE(waitFor(last));
	REQUIRE(waitUntil([&store] { return store.readsDone() >= 2; }));
	CHECK(store.readsDone() == 2);
}

TEST_CASE("closing the store writes the capture asked for and drops the reads not started")
{
	TempDirectory dir;
	const Gops gops = makeGops(4);
	auto store = std::make_unique<ReplayStore>();
	store->write(captureOf(dir.path(), {sourceOf("a", gops)}, "one"));
	store->waitUntilIdle();
	const fs::path manifest = dir.path() / "one.tplp";
	std::atomic<bool> closing{false};
	const HeldWrites writes;
	const HeldRead held(manifest);
	store->write(captureOf(dir.path(), {sourceOf("a", gops)}, "two"));
	const std::shared_ptr<const StoreRead> running = store->readIndex(manifest);
	REQUIRE(HeldRead::waitAsked());
	const std::shared_ptr<const StoreRead> index = store->readIndex(manifest);
	const std::shared_ptr<const StoreRead> look = store->lookFor(manifest);
	std::thread later([&closing] {
		while (!closing) {
			std::this_thread::yield();
		}
		// Long enough for the store to have begun to close, which nothing tells.
		std::this_thread::sleep_for(std::chrono::milliseconds(500));
		HeldRead::letGo();
		HeldWrites::letGo();
	});
	closing = true;
	store.reset();
	later.join();
	CHECK(fs::exists(dir.path() / "two.tplp"));
	CHECK(running->index());
	CHECK_FALSE(index->done());
	CHECK_FALSE(look->done());
}

TEST_CASE("a store whose threads cannot be made says so and leaves none running")
{
	if (!tapeloop::test::kAllocationFailures) {
		SKIP("allocation failures cannot be injected in this configuration");
	}
	size_t failures = 0;
	bool failed = true;
	while (failed) {
		const tapeloop::test::AllocationFailure failure(failures);
		try {
			const ReplayStore store;
			failed = false;
		} catch (const std::bad_alloc &) {
			++failures;
		}
	}
	// Each thread's start is one of them.
	CHECK(failures >= 2);
}

TEST_CASE("the store takes reads from one thread while another captures")
{
	TempDirectory dir;
	const Gops gops = makeGops(4);
	ReplayStore store;
	store.write(captureOf(dir.path(), {sourceOf("a", gops)}, "one"));
	store.waitUntilIdle();
	std::thread capturing([&] {
		for (int i = 0; i < 10; ++i) {
			store.write(captureOf(dir.path(), {sourceOf("a", gops)}, "replay"));
		}
	});
	size_t missing = 0;
	for (int i = 0; i < 50; ++i) {
		const std::shared_ptr<const StoreRead> index = store.readIndex(dir.path() / "one.tplp");
		// Let go of at any moment of the read.
		store.readIndex(dir.path() / "one.tplp");
		if (!waitFor(index) || !index->index()) {
			++missing;
		}
	}
	capturing.join();
	CHECK(missing == 0);
}

TEST_CASE("the store's thread writes at a low I/O priority")
{
	ReplayStore store;
	TempDirectory dir;
	// Once a job has run, the thread has tried.
	store.scan(dir.path());
	store.waitUntilIdle();
#if defined(_WIN32) || defined(__linux__) || defined(__APPLE__)
	CHECK(store.lowPriority() == true);
#else
	CHECK(store.lowPriority() == false);
#endif
}
