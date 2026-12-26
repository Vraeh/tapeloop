// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "core/AudioRing.hpp"

#include "AllocationCounter.hpp"
#include "FakeAudioEncoder.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <future>
#include <limits>
#include <memory>
#include <new>
#include <optional>
#include <thread>
#include <vector>

using tapeloop::AudioBlock;
using tapeloop::AudioCodec;
using tapeloop::AudioEncodeStatus;
using tapeloop::AudioFormat;
using tapeloop::AudioPacketRecord;
using tapeloop::AudioPacketSink;
using tapeloop::AudioRing;
using tapeloop::AudioRingStats;
using tapeloop::AudioRun;
using tapeloop::EncodedAudioPacket;
using tapeloop::kAudioBlockPackets;
using tapeloop::Nanoseconds;
using tapeloop::test::AllocationCounter;
using tapeloop::test::AllocationFailure;
using tapeloop::test::encodeSilence;
using tapeloop::test::FakeAudioEncoder;
using tapeloop::test::HeldSamples;
using tapeloop::test::LiveBytes;

using namespace std::chrono_literals;

namespace {

using Blocks = std::vector<std::shared_ptr<const AudioBlock>>;

constexpr AudioFormat kStereo{48000, 2, 2};
constexpr AudioFormat kMono{44100, 1, 1};
constexpr Nanoseconds kStart{5'000'000'000};
constexpr uint32_t kPacket = 1024;

// Puts every packet of an encoder in a ring that has the memory for them.
class RingSink final : public AudioPacketSink {
public:
	explicit RingSink(AudioRing &ring) : ring_(ring) {}

	void take(const EncodedAudioPacket &packet) noexcept override { ring_.push(packet); }

private:
	AudioRing &ring_;
};

// Encodes into a ring. The first packet of a run comes with its third packet of audio, as
// the encoder holds two back.
class Recorder {
public:
	explicit Recorder(AudioRing &ring) : ring_(ring), sink_(ring) {}

	std::shared_ptr<const AudioRun> start(Nanoseconds time, const AudioFormat &format = kStereo)
	{
		REQUIRE(encoder.start(format, time) == AudioEncodeStatus::Ok);
		ring_.startRun(encoder.run());
		return encoder.run();
	}
	void encode(uint32_t frames) { REQUIRE(encodeSilence(encoder, frames, sink_) == AudioEncodeStatus::Ok); }
	void finish() { REQUIRE(encoder.finish(sink_) == AudioEncodeStatus::Ok); }

	// A whole run: its priming and a packet for every 1024 frames.
	std::shared_ptr<const AudioRun> record(Nanoseconds time, uint32_t frames, const AudioFormat &format = kStereo)
	{
		const std::shared_ptr<const AudioRun> run = start(time, format);
		encode(frames);
		finish();
		return run;
	}

	FakeAudioEncoder encoder;

private:
	AudioRing &ring_;
	RingSink sink_;
};

// A packet by where it is in which run, counted from the first one heard: -1 is the priming.
struct Place {
	const AudioRun *run = nullptr;
	int64_t packet = 0;

	bool operator==(const Place &) const = default;
};

std::vector<Place> places(const AudioRun &run, int64_t first, int64_t last)
{
	std::vector<Place> result;
	for (int64_t packet = first; packet <= last; ++packet) {
		result.push_back({&run, packet});
	}
	return result;
}

std::vector<Place> operator+(std::vector<Place> a, const std::vector<Place> &b)
{
	a.insert(a.end(), b.begin(), b.end());
	return a;
}

std::vector<Place> placesIn(const Blocks &blocks)
{
	std::vector<Place> result;
	for (const auto &block : blocks) {
		for (size_t i = 0; i < block->packets().size(); ++i) {
			result.push_back({&block->run(), static_cast<int64_t>(block->firstIndex() + i) - 1});
		}
	}
	return result;
}

Blocks allBlocks(const AudioRing &ring)
{
	return ring.clip(Nanoseconds::min(), Nanoseconds::max());
}

std::vector<Place> held(const AudioRing &ring)
{
	return placesIn(allBlocks(ring));
}

std::vector<size_t> sizesOf(const Blocks &blocks)
{
	std::vector<size_t> sizes;
	for (const auto &block : blocks) {
		sizes.push_back(block->packets().size());
	}
	return sizes;
}

// Every packet is where it says in its run, with the bytes, the time and the flag the encoder
// gave it.
bool asEncoded(const AudioBlock &block)
{
	if (block.packets().empty() || block.packets().size() > kAudioBlockPackets) {
		return false;
	}
	size_t bytes = 0;
	for (size_t i = 0; i < block.packets().size(); ++i) {
		const AudioPacketRecord &packet = block.packets()[i];
		const std::optional<HeldSamples> samples = FakeAudioEncoder::heldSamples(block.packetData(i));
		const int64_t first = (static_cast<int64_t>(block.firstIndex() + i) - 1) * kPacket;
		if (samples != HeldSamples{first, packet.samples, block.run().start} ||
		    packet.time != block.run().timeOf(first) || packet.preroll != (first < 0)) {
			return false;
		}
		bytes += packet.size;
	}
	return bytes == block.byteSize();
}

// All that is held is as it was encoded and in the order it is heard, no run has a hole or
// lacks its start, and the stats say what there is. Only for a ring never cleared.
bool consistent(const AudioRing &ring)
{
	const Blocks blocks = allBlocks(ring);
	const AudioRingStats stats = ring.stats();
	size_t bytes = 0;
	size_t packets = 0;
	size_t configBytes = 0;
	const AudioBlock *previous = nullptr;
	for (const auto &block : blocks) {
		if (!asEncoded(*block)) {
			return false;
		}
		if (previous && &previous->run() == &block->run()) {
			if (block->firstIndex() != previous->firstIndex() + previous->packets().size()) {
				return false;
			}
		} else {
			if (block->firstIndex() != 0 || (previous && previous->lastTime() >= block->run().start)) {
				return false;
			}
			configBytes += block->run().config.size();
		}
		bytes += block->byteSize();
		packets += block->packets().size();
		previous = block.get();
	}
	return stats.bytes == bytes && stats.packetCount == packets && stats.blockCount == blocks.size() &&
	       stats.configBytes == configBytes &&
	       stats.oldestTime == (blocks.empty() ? 0ns : blocks.front()->startTime()) &&
	       stats.newestTime == (blocks.empty() ? 0ns : blocks.back()->lastTime());
}

// A packet that says nothing of what it holds, for the tests of its other fields.
EncodedAudioPacket packetAt(Nanoseconds time, uint32_t samples = kPacket, bool preroll = false)
{
	static constexpr std::array<uint8_t, 1> kData{};
	return {kData, time, samples, preroll};
}

std::shared_ptr<const AudioRun> runAt(Nanoseconds start, const AudioFormat &format = kStereo)
{
	return std::make_shared<const AudioRun>(AudioRun{AudioCodec::AacLc, format, {0x11, 0x90}, start});
}

} // namespace

TEST_CASE("AudioRing starts empty")
{
	const AudioRing ring;
	CHECK(allBlocks(ring).empty());
	const AudioRingStats stats = ring.stats();
	CHECK(stats.bytes == 0);
	CHECK(stats.blockCount == 0);
	CHECK(stats.packetCount == 0);
	CHECK(stats.configBytes == 0);
	CHECK(stats.oldestTime == 0ns);
	CHECK(stats.newestTime == 0ns);
	CHECK(stats.refusedPackets == 0);
	CHECK(stats.runs == 0);
}

TEST_CASE("AudioRing keeps a run in blocks of twenty-four packets")
{
	AudioRing ring;
	Recorder recorder(ring);
	const std::shared_ptr<const AudioRun> run = recorder.record(kStart, 60 * kPacket - 100);

	const Blocks blocks = allBlocks(ring);
	CHECK(sizesOf(blocks) == std::vector<size_t>{24, 24, 13});
	CHECK(placesIn(blocks) == places(*run, -1, 59));
	CHECK(blocks[0]->firstIndex() == 0);
	CHECK(blocks[1]->firstIndex() == 24);
	CHECK(blocks[2]->firstIndex() == 48);
	CHECK(blocks[2]->packets().back().samples == kPacket - 100);
	CHECK(consistent(ring));

	const AudioRingStats stats = ring.stats();
	CHECK(stats.bytes == 61 * 512);
	CHECK(stats.blockCount == 3);
	CHECK(stats.packetCount == 61);
	CHECK(stats.configBytes == 4);
	CHECK(stats.oldestTime == kStart - 21'333'333ns);
	CHECK(stats.newestTime == kStart + 1'258'666'666ns);
	CHECK(stats.refusedPackets == 0);
	CHECK(stats.runs == 1);
}

TEST_CASE("AudioRing clips the blocks that meet a range")
{
	AudioRing ring;
	Recorder recorder(ring);
	const std::shared_ptr<const AudioRun> run = recorder.record(kStart, 60 * kPacket);
	const Blocks all = allBlocks(ring);
	REQUIRE(all.size() == 3);

	// The second block goes from the packet 23 of what is heard to the end of the 46.
	const Nanoseconds second = run->timeOf(23 * kPacket);
	const Nanoseconds third = run->timeOf(47 * kPacket);
	const auto firsts = [&](Nanoseconds from, Nanoseconds to) {
		std::vector<uint64_t> indexes;
		for (const auto &block : ring.clip(from, to)) {
			indexes.push_back(block->firstIndex());
		}
		return indexes;
	};
	using Firsts = std::vector<uint64_t>;

	CHECK(firsts(second + 1ms, third) == Firsts{24});
	CHECK(firsts(second + 1ms, third + 1ns) == Firsts{24, 48});
	CHECK(firsts(second + 1ns, second + 2ns) == Firsts{24});
	CHECK(firsts(third - 1ns, third) == Firsts{24});
	CHECK(firsts(second - 1ms, third) == Firsts{0, 24});
	CHECK(firsts(second - 1ms, second) == Firsts{0});
	CHECK(firsts(run->timeOf(59 * kPacket), Nanoseconds::max()) == Firsts{48});
	CHECK(firsts(run->timeOf(60 * kPacket) + 1ns, Nanoseconds::max()).empty());
	// The priming is part of the first block.
	CHECK(firsts(kStart - 1ms, kStart) == Firsts{0});
	CHECK(firsts(Nanoseconds::min(), kStart - 21'333'333ns).empty());
	CHECK(firsts(Nanoseconds::min(), kStart - 21'333'332ns) == Firsts{0});

	CHECK(firsts(third, third).empty());
	CHECK(firsts(third, second).empty());
	CHECK(firsts(Nanoseconds::max(), Nanoseconds::min()).empty());

	// Blocks that are full are shared, not copied.
	CHECK(ring.clip(second, third)[1] == all[1]);
}

TEST_CASE("AudioRing clips a block whose end was rounded down")
{
	// The packet before the one at `next` ends at `next` and 1 ns before it by its length.
	AudioRing ring;
	const std::shared_ptr<const AudioRun> run = runAt(kStart);
	ring.startRun(run);
	const Nanoseconds next = run->timeOf(3 * kPacket);
	ring.push(packetAt(run->timeOf(2 * kPacket)));
	REQUIRE(allBlocks(ring).front()->endTime() == next - 1ns);

	CHECK(ring.clip(next - 1ns, next).size() == 1);
	CHECK(ring.clip(next, next + 1ns).empty());
}

TEST_CASE("AudioRing clips reach into the block being filled")
{
	AudioRing ring;
	Recorder recorder(ring);
	const std::shared_ptr<const AudioRun> run = recorder.start(kStart);
	recorder.encode(30 * kPacket);

	const Nanoseconds from = run->timeOf(25 * kPacket);
	const Blocks clip = ring.clip(from, Nanoseconds::max());
	REQUIRE(clip.size() == 1);
	CHECK(placesIn(clip) == places(*run, 23, 27));

	recorder.encode(5 * kPacket);
	CHECK(placesIn(clip) == places(*run, 23, 27));
	CHECK(asEncoded(*clip.front()));
	CHECK(placesIn(ring.clip(from, Nanoseconds::max())) == places(*run, 23, 32));
}

TEST_CASE("AudioRing clips every block that meets the range where runs are short")
{
	// A run that starts within the last packet of another and ends before it does, and then a
	// third one. Neither their starts nor their ends are in order.
	AudioRing ring;
	Recorder recorder(ring);
	const std::shared_ptr<const AudioRun> first = recorder.record(kStart, kPacket);
	const std::shared_ptr<const AudioRun> second = recorder.record(kStart + 2ms, 48);
	const std::shared_ptr<const AudioRun> third = recorder.record(kStart + 3ms, kPacket);
	REQUIRE(held(ring) == places(*first, -1, 0) + places(*second, -1, 0) + places(*third, -1, 0));
	REQUIRE(consistent(ring));

	CHECK(placesIn(ring.clip(kStart + 10ms, kStart + 11ms)) == places(*first, -1, 0) + places(*third, -1, 0));
	CHECK(placesIn(ring.clip(kStart + 22ms, kStart + 23ms)) == places(*third, -1, 0));
	CHECK(placesIn(ring.clip(kStart + 2500us, kStart + 2600us)) == held(ring));
}

TEST_CASE("AudioRing starts another block with every run")
{
	AudioRing ring;
	Recorder recorder(ring);
	const std::shared_ptr<const AudioRun> first = recorder.record(kStart, 9 * kPacket);
	// Alike in everything but the object, then with a gap, and in another format.
	const std::shared_ptr<const AudioRun> second = recorder.record(first->timeOf(9 * kPacket), 4 * kPacket);
	const std::shared_ptr<const AudioRun> third = recorder.record(kStart + 1s, 30 * kPacket, kMono);
	CHECK(sizesOf(allBlocks(ring)) == std::vector<size_t>{10, 5, 24, 7});
	CHECK(held(ring) == places(*first, -1, 8) + places(*second, -1, 3) + places(*third, -1, 29));
	CHECK(consistent(ring));

	const AudioRingStats stats = ring.stats();
	CHECK(stats.runs == 3);
	CHECK(stats.configBytes == 3 * 4);
	CHECK(stats.refusedPackets == 0);
}

TEST_CASE("AudioRing makes way for a run that starts earlier")
{
	AudioRing ring;
	Recorder recorder(ring);
	const std::shared_ptr<const AudioRun> before = recorder.record(kStart - 100ms, 2 * kPacket);
	const std::shared_ptr<const AudioRun> run = recorder.start(kStart);
	recorder.encode(62 * kPacket);
	const Blocks old = allBlocks(ring);
	REQUIRE(sizesOf(old) == std::vector<size_t>{3, 24, 24, 13});

	struct Scenario {
		const char *name;
		Nanoseconds start;
		// The last packet that stays of the run, none of it if -2, and the sizes of the blocks
		// then.
		int64_t last;
		std::vector<size_t> sizes;
		// How many of the blocks are the ones there were.
		size_t same;
	};
	const auto timeOf = [&](int64_t packet) {
		return run->timeOf(packet * kPacket);
	};
	const Scenario scenario = GENERATE_COPY(values<Scenario>({
		{"after everything", timeOf(60), 59, {3, 24, 24, 13}, 3},
		{"inside the last packet", timeOf(59) + 1ns, 59, {3, 24, 24, 13}, 3},
		{"at the last packet", timeOf(59), 58, {3, 24, 24, 12}, 3},
		{"inside the block being filled", timeOf(50), 49, {3, 24, 24, 3}, 3},
		{"at the second packet of the block being filled", timeOf(48), 47, {3, 24, 24, 1}, 3},
		{"at the start of the block being filled", timeOf(47), 46, {3, 24, 24}, 3},
		{"just before the end of a full block", timeOf(46), 45, {3, 24, 23}, 2},
		{"inside a full block", timeOf(30), 29, {3, 24, 7}, 2},
		{"inside a packet of a full block", timeOf(30) + 10ms, 30, {3, 24, 8}, 2},
		{"at the edge of two blocks", timeOf(23), 22, {3, 24}, 2},
		{"inside the first block of the run", timeOf(5), 4, {3, 6}, 1},
		{"just after the start of the run", kStart + 1ns, 0, {3, 2}, 1},
		{"at the start of the run", kStart, -2, {3}, 1},
		{"inside the priming of the run", kStart - 1ns, -2, {3}, 1},
	}));
	CAPTURE(scenario.name);

	Recorder other(ring);
	const std::shared_ptr<const AudioRun> next = other.start(scenario.start);
	const Blocks left = allBlocks(ring);
	const std::vector<Place> staying =
		places(*before, -1, 1) + (scenario.last < 0 ? std::vector<Place>{} : places(*run, -1, scenario.last));
	CHECK(placesIn(left) == staying);
	CHECK(sizesOf(left) == scenario.sizes);
	REQUIRE(left.size() >= scenario.same);
	CHECK(std::equal(left.begin(), left.begin() + static_cast<std::ptrdiff_t>(scenario.same), old.begin()));
	CHECK(consistent(ring));

	other.encode(40 * kPacket);
	other.finish();
	CHECK(held(ring) == staying + places(*next, -1, 39));
	CHECK(consistent(ring));
	CHECK(ring.stats().runs == 3);
	CHECK(ring.stats().refusedPackets == 0);

	// What was cut before still has it all.
	CHECK(placesIn(old) == places(*before, -1, 1) + places(*run, -1, 59));
	CHECK(std::all_of(old.begin(), old.end(), [](const auto &block) { return asEncoded(*block); }));
}

TEST_CASE("AudioRing makes way across several runs")
{
	AudioRing ring;
	Recorder recorder(ring);
	const std::shared_ptr<const AudioRun> first = recorder.record(kStart, 60 * kPacket);
	recorder.record(kStart + 1300ms, 10 * kPacket);
	recorder.record(kStart + 1600ms, 50 * kPacket, kMono);
	REQUIRE(ring.stats().configBytes == 12);

	SECTION("into the first of them")
	{
		const std::shared_ptr<const AudioRun> last = recorder.record(kStart + 100ms, 3 * kPacket);
		// 100 ms are 4.7 packets.
		CHECK(held(ring) == places(*first, -1, 4) + places(*last, -1, 2));
		CHECK(ring.stats().configBytes == 8);
	}
	SECTION("before everything")
	{
		const std::shared_ptr<const AudioRun> last = recorder.record(kStart - 1h, 3 * kPacket);
		CHECK(held(ring) == places(*last, -1, 2));
		CHECK(ring.stats().configBytes == 4);
	}
	SECTION("as early as a time can be")
	{
		ring.startRun(runAt(Nanoseconds::min()));
		CHECK(held(ring).empty());
		CHECK(ring.stats().newestTime == 0ns);
	}
	CHECK(consistent(ring));
	CHECK(ring.stats().runs == 4);
}

TEST_CASE("AudioRing leaves no priming of a run that gave way")
{
	// The priming is timed before the new run starts, but nothing it was for is left. In
	// another format, it would cut the audio around it in two.
	AudioRing ring;
	Recorder recorder(ring);
	const std::shared_ptr<const AudioRun> first = recorder.record(kStart, 10 * kPacket);
	const Nanoseconds end = first->timeOf(10 * kPacket);

	SECTION("with audio after it")
	{
		recorder.record(end + 5ms, 5 * kPacket, kMono);
	}
	SECTION("alone, of a run that starts after the new one")
	{
		recorder.start(end + 5ms, kMono);
		recorder.encode(2 * kPacket);
		REQUIRE(held(ring).size() == 12);
	}
	SECTION("alone, of a run that starts before the new one")
	{
		recorder.start(end - 5ms, kMono);
		recorder.encode(2 * kPacket);
		REQUIRE(held(ring).size() == 12);
	}
	const std::shared_ptr<const AudioRun> last = recorder.record(end, 3 * kPacket);
	CHECK(held(ring) == places(*first, -1, 9) + places(*last, -1, 2));
	CHECK(consistent(ring));
}

TEST_CASE("AudioRing takes a packet across the start of its run as heard from there")
{
	// Priming of 2112 samples, as CoreAudio has it: the third packet starts 64 samples before
	// the run and is heard.
	AudioRing ring;
	const std::shared_ptr<const AudioRun> run = runAt(kStart);
	ring.startRun(run);
	for (int64_t packet = 0; packet < 5; ++packet) {
		ring.push(packetAt(run->timeOf(packet * kPacket - 2112), kPacket, packet < 2));
	}
	const auto times = [&] {
		std::vector<Nanoseconds> result;
		for (const auto &block : allBlocks(ring)) {
			for (const AudioPacketRecord &packet : block->packets()) {
				result.push_back(packet.time);
			}
		}
		return result;
	};
	REQUIRE(times().size() == 5);
	REQUIRE(times()[2] == kStart - 1'333'333ns);

	SECTION("a run that starts after it")
	{
		ring.startRun(runAt(kStart + 1ns));
		CHECK(times() == std::vector<Nanoseconds>{kStart - 44ms, kStart - 22'666'666ns, kStart - 1'333'333ns});
	}
	SECTION("a run that starts inside it, before any of it is heard")
	{
		ring.startRun(runAt(kStart - 1ms));
		CHECK(times().empty());
	}
	SECTION("a run that starts with it")
	{
		ring.startRun(runAt(kStart));
		CHECK(times().empty());
	}
	CHECK(ring.stats().refusedPackets == 0);
}

TEST_CASE("AudioRing takes a run that starts again as a new one")
{
	AudioRing ring;
	const std::shared_ptr<const AudioRun> run = runAt(kStart);
	const auto pushFive = [&](const AudioRun &of) {
		for (int64_t packet = -1; packet < 4; ++packet) {
			ring.push(packetAt(of.timeOf(packet * kPacket), kPacket, packet < 0));
		}
	};
	ring.startRun(run);
	pushFive(*run);
	SECTION("at once") {}
	SECTION("after another one")
	{
		const std::shared_ptr<const AudioRun> between = runAt(kStart + 1s);
		ring.startRun(between);
		pushFive(*between);
	}

	ring.startRun(run);
	CHECK(held(ring).empty());
	pushFive(*run);
	CHECK(held(ring) == places(*run, -1, 3));
	CHECK(ring.stats().configBytes == 2);
	CHECK(ring.stats().refusedPackets == 0);
}

TEST_CASE("AudioRing refuses the packets no reader could use")
{
	AudioRing ring;
	const std::shared_ptr<const AudioRun> run = runAt(kStart);
	ring.startRun(run);
	ring.push(packetAt(kStart, 65'535));
	ring.push(packetAt(kStart + 2s, 1));
	REQUIRE(held(ring).size() == 2);
	REQUIRE(ring.stats().refusedPackets == 0);

	const EncodedAudioPacket bad = GENERATE(packetAt(kStart + 3s, 0), packetAt(kStart + 3s, 65'536),
						packetAt(kStart + 3s, std::numeric_limits<uint32_t>::max()),
						packetAt(kStart + 2s), packetAt(kStart + 1s),
						packetAt(Nanoseconds::min()),
						EncodedAudioPacket{{}, kStart + 3s, kPacket, false});
	CAPTURE(bad.time, bad.samples, bad.data.size());
	ring.push(bad);
	CHECK(held(ring).size() == 2);
	CHECK(ring.stats().refusedPackets == 1);

	// A good one would leave a hole behind it.
	ring.push(packetAt(kStart + 4s));
	CHECK(held(ring).size() == 2);
	CHECK(ring.stats().refusedPackets == 2);
	CHECK(ring.stats().runs == 1);

	// The times of another run have nothing to do with those of the last.
	const std::shared_ptr<const AudioRun> next = runAt(kStart + 3s);
	ring.startRun(next);
	ring.push(packetAt(kStart + 1s, kPacket, true));
	ring.push(packetAt(kStart + 3s));
	CHECK(held(ring) == places(*run, -1, 0) + places(*next, -1, 0));
	CHECK(ring.stats().refusedPackets == 2);
	CHECK(ring.stats().runs == 2);
}

TEST_CASE("AudioRing refuses packets while no run is open")
{
	AudioRing ring;
	ring.push(packetAt(kStart));
	CHECK(ring.stats().refusedPackets == 1);

	const std::shared_ptr<const AudioRun> run = runAt(kStart);
	ring.startRun(run);
	ring.push(packetAt(kStart));
	CHECK(held(ring).size() == 1);

	SECTION("no run")
	{
		ring.startRun(nullptr);
		CHECK(ring.stats().runs == 1);
	}
	SECTION("a run in no format")
	{
		ring.startRun(
			runAt(kStart + 1s, GENERATE(AudioFormat{0, 2, 2}, AudioFormat{48000, 2, 1}, AudioFormat{})));
		CHECK(ring.stats().runs == 2);
	}
	ring.push(packetAt(kStart + 1s));
	CHECK(held(ring) == places(*run, -1, -1));
	CHECK(ring.stats().refusedPackets == 2);

	const std::shared_ptr<const AudioRun> next = runAt(kStart + 1s);
	ring.startRun(next);
	ring.push(packetAt(kStart + 1s));
	CHECK(held(ring) == places(*run, -1, -1) + places(*next, -1, -1));
	CHECK(ring.stats().refusedPackets == 2);
}

TEST_CASE("AudioRing goes on with its run after a clear")
{
	AudioRing ring;
	Recorder recorder(ring);
	const std::shared_ptr<const AudioRun> run = recorder.start(kStart);
	recorder.encode(32 * kPacket);
	REQUIRE(held(ring) == places(*run, -1, 29));

	ring.clear();
	CHECK(held(ring).empty());
	const AudioRingStats cleared = ring.stats();
	CHECK(cleared.bytes == 0);
	CHECK(cleared.blockCount == 0);
	CHECK(cleared.packetCount == 0);
	CHECK(cleared.configBytes == 0);
	CHECK(cleared.oldestTime == 0ns);
	CHECK(cleared.newestTime == 0ns);
	CHECK(cleared.runs == 0);

	recorder.encode(40 * kPacket);
	CHECK(held(ring) == places(*run, 30, 69));
	const Blocks blocks = allBlocks(ring);
	CHECK(blocks.front()->firstIndex() == 31);
	CHECK(std::all_of(blocks.begin(), blocks.end(), [](const auto &block) { return asEncoded(*block); }));

	// It also remembers how far the run got, and that it waits for another one.
	ring.clear();
	ring.push(packetAt(run->timeOf(69 * kPacket)));
	CHECK(ring.stats().refusedPackets == 1);
	ring.clear();
	CHECK(ring.stats().refusedPackets == 0);
	ring.push(packetAt(run->timeOf(70 * kPacket)));
	CHECK(held(ring).empty());
	CHECK(ring.stats().refusedPackets == 1);
}

TEST_CASE("AudioRing clips stay readable whatever becomes of the ring")
{
	std::shared_ptr<const AudioRun> run;
	Blocks clip;
	{
		AudioRing ring;
		Recorder recorder(ring);
		run = recorder.record(kStart, 60 * kPacket);
		clip = allBlocks(ring);
		recorder.record(kStart + 100ms, 5 * kPacket);
		ring.clear();
	}
	const AudioRun *address = run.get();
	run.reset();

	REQUIRE(clip.size() == 3);
	CHECK(placesIn(clip) == places(*address, -1, 59));
	CHECK(clip.front()->run().config == FakeAudioEncoder::configFor(kStereo));
	CHECK(std::all_of(clip.begin(), clip.end(), [](const auto &block) { return asEncoded(*block); }));
}

TEST_CASE("AudioRing does not allocate per packet in steady state")
{
	if (!tapeloop::test::kAllocationHooks) {
		SKIP("operator new cannot be replaced under this sanitizer");
	}

	class CountingSink final : public AudioPacketSink {
	public:
		explicit CountingSink(AudioRing &ring) : ring_(ring) {}

		void take(const EncodedAudioPacket &packet) noexcept override
		{
			AllocationCounter counter;
			ring_.push(packet);
			// The first packet of a block seals the one before it.
			size_t &most = packets_++ % kAudioBlockPackets == 0 ? sealing : appending;
			most = std::max(most, counter.count());
		}

		size_t sealing = 0;
		size_t appending = 0;

	private:
		AudioRing &ring_;
		size_t packets_ = 0;
	};

	AudioRing ring;
	FakeAudioEncoder encoder;
	REQUIRE(encoder.start(kStereo, kStart) == AudioEncodeStatus::Ok);
	ring.startRun(encoder.run());
	CountingSink sink(ring);
	REQUIRE(encodeSilence(encoder, 50 * kPacket, sink) == AudioEncodeStatus::Ok);
	sink.sealing = 0;
	sink.appending = 0;

	REQUIRE(encodeSilence(encoder, 5000 * kPacket, sink) == AudioEncodeStatus::Ok);
	CHECK(ring.stats().packetCount == 5049);
	CHECK(sink.appending == 0);
	// The block, its bytes, its packet table, and now and then a new node and map for the
	// deque of blocks. The run is shared, not copied.
	if (tapeloop::test::kExactAllocationCounts) {
		CHECK(sink.sealing >= 3);
		CHECK(sink.sealing <= 5);
	}
}

TEST_CASE("AudioRing gives back the memory of packets that were too large")
{
	if (!tapeloop::test::kAllocationHooks) {
		SKIP("operator new cannot be replaced under this sanitizer");
	}

	LiveBytes live;
	AudioRing ring;
	Recorder recorder(ring);
	recorder.encoder.packetSize = 100'000;
	recorder.record(kStart, 23 * kPacket);
	REQUIRE(ring.stats().bytes == 2'400'000);

	SECTION("once another block is full")
	{
		recorder.encoder.packetSize = 500;
		recorder.start(kStart + 1s);
		recorder.encode(25 * kPacket);
		REQUIRE(ring.stats().packetCount == 48);
		const int64_t before = live.bytes();
		recorder.encode(kPacket);
		CHECK(live.bytes() < before - 2'000'000);
	}
	SECTION("once another run ends")
	{
		recorder.encoder.packetSize = 500;
		recorder.record(kStart + 1s, 5 * kPacket);
		const int64_t before = live.bytes();
		ring.startRun(nullptr);
		CHECK(live.bytes() < before - 2'000'000);
	}
	SECTION("when it is emptied")
	{
		ring.clear();
		CHECK(live.bytes() < 1'000'000);
	}
}

TEST_CASE("AudioRing frees what it lets go of once others can use it again")
{
	// The run goes with the last block of it, and another thread reads the ring just then.
	AudioRing ring;
	std::future<void> read;
	int freed = 0;
	bool blocked = false;
	const auto start = [&](Nanoseconds time) {
		const std::shared_ptr<const AudioRun> run(
			new AudioRun{AudioCodec::AacLc, kStereo, {}, time}, [&](const AudioRun *gone) {
				delete gone;
				read = std::async(std::launch::async, [&ring] { ring.stats(); });
				blocked = blocked || read.wait_for(10s) != std::future_status::ready;
				++freed;
			});
		ring.startRun(run);
		for (int64_t packet = 0; packet < 30; ++packet) {
			ring.push(packetAt(run->timeOf(packet * kPacket)));
		}
	};
	start(kStart);
	start(kStart + 1s);
	REQUIRE(freed == 0);

	SECTION("when it is emptied")
	{
		ring.clear();
		CHECK(freed == 1);
	}
	SECTION("when a run takes the place of others")
	{
		ring.startRun(runAt(kStart));
		CHECK(freed == 2);
	}
	ring.startRun(nullptr);
	ring.clear();
	CHECK(freed == 2);
	CHECK_FALSE(blocked);
}

TEST_CASE("AudioRing loses only the packet when an allocation fails")
{
	if (!tapeloop::test::kAllocationFailures) {
		SKIP("allocation failures cannot be injected in this configuration");
	}

	struct Scenario {
		const char *name;
		uint32_t before;
		size_t size;
		// Allocations of the push there, on any standard library.
		size_t atLeast;
	};
	const Scenario scenario = GENERATE(values<Scenario>({
		{"the first packet", 0, 512, 2},
		{"one that makes the buffer grow", 3, 100'000, 1},
		{"one that seals a block", kAudioBlockPackets, 512, 3},
		// The deque of blocks gets another node somewhere here.
		{"one that seals the 31st block", 31 * kAudioBlockPackets, 512, 3},
		{"one that seals the 32nd block", 32 * kAudioBlockPackets, 512, 3},
		{"one that seals the 33rd block", 33 * kAudioBlockPackets, 512, 3},
	}));
	CAPTURE(scenario.name);

	size_t failures = 0;
	for (bool triggered = true; triggered;) {
		CAPTURE(failures);
		AudioRing ring;
		Recorder recorder(ring);
		const std::shared_ptr<const AudioRun> run = recorder.start(kStart);
		if (scenario.before > 0) {
			recorder.encode((scenario.before + 1) * kPacket);
		}
		REQUIRE(ring.stats().packetCount == scenario.before);
		const std::vector<Place> before = held(ring);
		const AudioRingStats old = ring.stats();

		// Only its size and its time matter here.
		const int64_t next = static_cast<int64_t>(scenario.before) - 1;
		const std::vector<uint8_t> data(scenario.size);
		const EncodedAudioPacket packet{data, run->timeOf(next * kPacket), kPacket, next < 0};
		bool failed = false;
		{
			AllocationFailure failure(failures);
			try {
				ring.push(packet);
			} catch (const std::bad_alloc &) {
				failed = true;
			}
			triggered = failure.triggered();
		}
		REQUIRE(failed == triggered);
		if (!failed) {
			CHECK(ring.stats().packetCount == scenario.before + 1);
			break;
		}
		++failures;

		CHECK(held(ring) == before);
		CHECK(consistent(ring));
		CHECK(ring.stats().blockCount == old.blockCount);
		CHECK(ring.stats().refusedPackets == 0);
		// Whatever comes next of the run would follow a hole.
		ring.push(packet);
		CHECK(held(ring) == before);
		CHECK(ring.stats().refusedPackets == 1);

		const std::shared_ptr<const AudioRun> another =
			recorder.record(run->timeOf(next * kPacket), 30 * kPacket);
		const std::vector<Place> after = held(ring);
		CHECK(after == (scenario.before > 0 ? before : std::vector<Place>{}) + places(*another, -1, 29));
		CHECK(consistent(ring));
		CHECK(ring.stats().refusedPackets == 1);
	}
	CHECK(failures >= scenario.atLeast);
}

TEST_CASE("AudioRing changes nothing when starting a run fails")
{
	if (!tapeloop::test::kAllocationFailures) {
		SKIP("allocation failures cannot be injected in this configuration");
	}

	struct Scenario {
		const char *name;
		// Where the new run starts, in packets of the one that is open.
		int64_t start;
		size_t atLeast;
	};
	// The open run has 767 packets in 31 full blocks and one with 23.
	const Scenario scenario = GENERATE(values<Scenario>({
		{"after everything", 800, 3},
		{"inside the block being filled", 750, 3},
		{"at the start of the block being filled", 743, 0},
		{"inside a full block", 730, 4},
		{"at the edge of two full blocks", 719, 1},
		{"before everything", -10, 1},
	}));
	CAPTURE(scenario.name);

	size_t failures = 0;
	for (bool triggered = true; triggered;) {
		CAPTURE(failures);
		AudioRing ring;
		Recorder recorder(ring);
		const std::shared_ptr<const AudioRun> run = recorder.start(kStart);
		recorder.encode(768 * kPacket);
		const Blocks before = allBlocks(ring);
		const AudioRingStats old = ring.stats();
		REQUIRE(sizesOf(before).size() == 32);
		REQUIRE(before.back()->packets().size() == 23);

		const std::shared_ptr<const AudioRun> next = runAt(run->timeOf(scenario.start * kPacket));
		bool failed = false;
		{
			AllocationFailure failure(failures);
			try {
				ring.startRun(next);
			} catch (const std::bad_alloc &) {
				failed = true;
			}
			triggered = failure.triggered();
		}
		REQUIRE(failed == triggered);
		if (!failed) {
			const int64_t last = std::min<int64_t>(scenario.start, 766) - 1;
			CHECK(held(ring) == (last < 0 ? std::vector<Place>{} : places(*run, -1, last)));
			break;
		}
		++failures;

		const Blocks after = allBlocks(ring);
		CHECK(std::equal(after.begin(), after.end() - 1, before.begin(), before.end() - 1));
		CHECK(placesIn(after) == places(*run, -1, 765));
		CHECK(consistent(ring));
		CHECK(ring.stats().blockCount == old.blockCount);
		CHECK(ring.stats().runs == 1);

		// The run that was open goes on.
		recorder.encode(5 * kPacket);
		CHECK(held(ring) == places(*run, -1, 770));
		CHECK(consistent(ring));
		CHECK(ring.stats().refusedPackets == 0);
	}
	CHECK(failures >= scenario.atLeast);
}

TEST_CASE("AudioRing can be read while the audio thread pushes")
{
	AudioRing ring;
	std::atomic<bool> done{false};
	std::atomic<int> failures{0};
	std::atomic<int> clipsRead{0};

	// Blocks that touch have no hole between them, and what is heard is in order.
	const auto check = [&](const Blocks &blocks) {
		const AudioBlock *previous = nullptr;
		for (const auto &block : blocks) {
			if (!asEncoded(*block)) {
				++failures;
			}
			if (previous && &previous->run() == &block->run()
				    ? block->firstIndex() != previous->firstIndex() + previous->packets().size()
				    : previous && previous->lastTime() >= block->run().start) {
				++failures;
			}
			previous = block.get();
		}
		clipsRead += blocks.empty() ? 0 : 1;
	};

	std::thread producer([&] {
		RingSink sink(ring);
		FakeAudioEncoder encoder;
		encoder.packetSize = 64;
		Nanoseconds next = kStart;
		for (int run = 0; run < 600; ++run) {
			// Runs of up to 90 packets. Every third one starts half a second before the last
			// one ends, and every hundredth before everything.
			const uint32_t frames = static_cast<uint32_t>(run * 37 % 90 + 1) * kPacket;
			if (run % 100 == 99) {
				next = kStart - 1s;
			} else if (run % 3 == 2) {
				next -= 500ms;
			}
			if (encoder.start(run % 2 == 0 ? kStereo : kMono, next) != AudioEncodeStatus::Ok) {
				++failures;
			}
			const std::shared_ptr<const AudioRun> open = encoder.run();
			ring.startRun(open);
			for (uint32_t given = 0; given < frames; given += kPacket) {
				if (encodeSilence(encoder, kPacket, sink) != AudioEncodeStatus::Ok) {
					++failures;
				}
			}
			if (encoder.finish(sink) != AudioEncodeStatus::Ok) {
				++failures;
			}
			next = open->timeOf(frames);
			if (run % 250 == 249) {
				ring.clear();
			}
		}
		done = true;
	});
	std::thread whole([&] {
		while (!done) {
			check(ring.clip(Nanoseconds::min(), Nanoseconds::max()));
		}
	});
	std::thread recent([&] {
		while (!done) {
			const AudioRingStats stats = ring.stats();
			if (stats.blockCount > stats.packetCount || stats.packetCount * 64 != stats.bytes) {
				++failures;
			}
			check(ring.clip(stats.newestTime - 1s, stats.newestTime));
		}
	});

	producer.join();
	whole.join();
	recent.join();

	CHECK(failures == 0);
	CHECK(clipsRead > 0);
	CHECK(ring.stats().refusedPackets == 0);
	CHECK(ring.stats().runs == 100);
}
