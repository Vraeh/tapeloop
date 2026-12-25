// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "core/ReplayStore.hpp"

#include "core/FileIo.hpp"

#include "StoredReplays.hpp"
#include "TempDirectory.hpp"

#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <vector>

using tapeloop::Clip;
using tapeloop::Gop;
using tapeloop::ReplayStore;
using tapeloop::StoreRead;
using tapeloop::StoreResult;
using tapeloop::test::captureOf;
using tapeloop::test::fileBytes;
using tapeloop::test::Gops;
using tapeloop::test::makeGops;
using tapeloop::test::readManifest;
using tapeloop::test::requireReadsBack;
using tapeloop::test::slice;
using tapeloop::test::sourceOf;
using tapeloop::test::TempDirectory;

namespace fs = std::filesystem;

namespace {

// Keeps whoever writes a replay file waiting at its first step until it is let go: with
// it the store's thread is busy for as long as a test needs. Made after the store, so
// that a test that fails lets go before the store closes.
class HeldWrites {
public:
	HeldWrites()
	{
		held() = true;
		tapeloop::setFileHook([](tapeloop::FileStep, uint64_t, size_t) {
			while (held()) {
				std::this_thread::sleep_for(std::chrono::milliseconds(1));
			}
		});
	}
	~HeldWrites()
	{
		letGo();
		tapeloop::setFileHook(nullptr);
	}

	HeldWrites(const HeldWrites &) = delete;
	HeldWrites &operator=(const HeldWrites &) = delete;

	static void letGo() { held() = false; }

private:
	static std::atomic<bool> &held()
	{
		static std::atomic<bool> value{false};
		return value;
	}
};

bool waitFor(const std::shared_ptr<const StoreRead> &read)
{
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
	while (!read->done() && std::chrono::steady_clock::now() < deadline) {
		std::this_thread::sleep_for(std::chrono::milliseconds(1));
	}
	return read->done();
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

TEST_CASE("a read waits for the captures asked for and goes ahead of a scan")
{
	TempDirectory dir;
	const Gops gops = makeGops(4);
	ReplayStore store;
	const HeldWrites writes;
	store.write(captureOf(dir.path(), {sourceOf("a", gops)}, "one"));
	store.scan(dir.path());
	// Asked for before the replay is written: there is an index only if the capture went first.
	const std::shared_ptr<const StoreRead> index = store.readIndex(dir.path() / "two.tplp");
	store.write(captureOf(dir.path(), {sourceOf("a", gops)}, "two"));
	const std::shared_ptr<const StoreRead> late = store.lookFor(dir.path() / "two.tplp");
	CHECK(store.pending() == 3);
	CHECK_FALSE(index->done());
	CHECK_FALSE(index->index());
	CHECK_FALSE(late->found());
	HeldWrites::letGo();
	REQUIRE(waitFor(index));
	CHECK(index->index());
	REQUIRE(waitFor(late));
	CHECK(late->found());
	store.waitUntilIdle();
	CHECK(store.poll().size() == 3);

	// A scan alone in the queue lets a read asked for after it by.
	HeldWrites again;
	store.write(captureOf(dir.path(), {sourceOf("a", gops)}, "three"));
	store.scan(dir.path());
	const std::shared_ptr<const StoreRead> before = store.lookFor(dir.path() / "three.tplp");
	HeldWrites::letGo();
	bool scanned = false;
	while (!scanned) {
		for (const StoreResult &result : store.poll()) {
			if (result.kind == StoreResult::Kind::Scan) {
				scanned = true;
				CHECK(before->done());
			}
		}
	}
	CHECK(before->found());
}

TEST_CASE("a read nobody waits for any more is not made")
{
	TempDirectory dir;
	const Gops gops = makeGops(4);
	ReplayStore store;
	const HeldWrites writes;
	store.write(captureOf(dir.path(), {sourceOf("a", gops)}, "one"));
	store.readIndex(dir.path() / "one.tplp");
	store.lookFor(dir.path() / "one.tplp");
	const std::shared_ptr<const StoreRead> kept = store.readIndex(dir.path() / "one.tplp");
	HeldWrites::letGo();
	REQUIRE(waitFor(kept));
	while (store.readsDone() == 0) {
		std::this_thread::yield();
	}
	CHECK(store.readsDone() == 1);
}

TEST_CASE("closing the store writes the capture asked for and drops the reads")
{
	TempDirectory dir;
	const Gops gops = makeGops(4);
	auto store = std::make_unique<ReplayStore>();
	std::atomic<bool> closing{false};
	const HeldWrites writes;
	store->write(captureOf(dir.path(), {sourceOf("a", gops)}, "one"));
	const std::shared_ptr<const StoreRead> index = store->readIndex(dir.path() / "one.tplp");
	std::thread later([&closing] {
		while (!closing) {
			std::this_thread::yield();
		}
		// Long enough for the store to have begun to close, which nothing tells.
		std::this_thread::sleep_for(std::chrono::milliseconds(500));
		HeldWrites::letGo();
	});
	closing = true;
	store.reset();
	later.join();
	CHECK(fs::exists(dir.path() / "one.tplp"));
	CHECK_FALSE(index->done());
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
