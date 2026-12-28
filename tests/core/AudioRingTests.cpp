// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "core/AudioRing.hpp"
#include "core/AudioSlice.hpp"
#include "core/SourceBuffer.hpp"

#include "AllocationCounter.hpp"
#include "FakeAudioEncoder.hpp"
#include "SyntheticEncoder.hpp"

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
#include <map>
#include <memory>
#include <new>
#include <optional>
#include <random>
#include <set>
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
using tapeloop::AudioSlice;
using tapeloop::Clip;
using tapeloop::earliestStart;
using tapeloop::EncodedAudioPacket;
using tapeloop::EncodedPacket;
using tapeloop::Gop;
using tapeloop::kAudioBlockPackets;
using tapeloop::kRecentAudio;
using tapeloop::Nanoseconds;
using tapeloop::SourceBuffer;
using tapeloop::SourceBufferConfig;
using tapeloop::test::AllocationCounter;
using tapeloop::test::AllocationFailure;
using tapeloop::test::encodeSilence;
using tapeloop::test::FakeAudioEncoder;
using tapeloop::test::HeldSamples;
using tapeloop::test::LiveBytes;
using tapeloop::test::RingSink;
using tapeloop::test::SyntheticEncoder;

using namespace std::chrono_literals;

namespace {

using Blocks = std::vector<std::shared_ptr<const AudioBlock>>;

constexpr AudioFormat kStereo{48000, 2, 2};
constexpr AudioFormat kMono{44100, 1, 1};
constexpr Nanoseconds kStart{5'000'000'000};
constexpr uint32_t kPacket = 1024;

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
	void encode(uint32_t frames)
	{
		REQUIRE(encodeSilence(encoder, frames, sink_) == AudioEncodeStatus::Ok);
		REQUIRE(sink_.refused == 0);
	}
	void finish()
	{
		REQUIRE(encoder.finish(sink_) == AudioEncodeStatus::Ok);
		REQUIRE(sink_.refused == 0);
	}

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
// lacks its start, but for the first one if its first `gone` packets went, and the stats say
// what there is. Only for a ring never cleared.
bool consistent(const AudioRing &ring, int64_t gone = 0)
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
			if (block->firstIndex() != static_cast<uint64_t>(previous ? 0 : gone) ||
			    (previous && previous->lastTime() >= block->run().start)) {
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

// How many packets went before the first one held, or all of them if none is.
int64_t goneBefore(const AudioRing &ring)
{
	const Blocks blocks = allBlocks(ring);
	return blocks.empty() ? std::numeric_limits<int64_t>::max()
			      : static_cast<int64_t>(blocks.front()->firstIndex());
}

// Whether the audio of a run at 48 kHz from kStart on is held from the block with the packet
// before the one heard at this time.
bool startsAt(const AudioRing &ring, std::optional<Nanoseconds> time)
{
	if (!time) {
		return false;
	}
	// The run has one packet of priming, so this is the index of the one before.
	const int64_t before = (*time - kStart).count() * 48 / 1'000'000 / kPacket;
	const int64_t gone = goneBefore(ring);
	return gone <= before && before - gone < static_cast<int64_t>(kAudioBlockPackets);
}

// What is held once the audio nobody can need from `from` on is gone.
std::vector<Place> heldAfter(AudioRing &ring, Nanoseconds from)
{
	ring.evict(from, tapeloop::saturatingAdd(from, kRecentAudio));
	return held(ring);
}

// Whether the ring has all of the audio of a GOP, with no hole in it, and the packet before
// the first one heard.
bool covers(const AudioRing &ring, const Gop &gop)
{
	const Nanoseconds from = gop.startTime();
	const Nanoseconds to = gop.endTime();
	const AudioRun *run = nullptr;
	uint64_t next = 0;
	Nanoseconds covered = from;
	for (const auto &block : ring.clip(from, to)) {
		for (size_t i = 0; i < block->packets().size(); ++i) {
			const AudioPacketRecord &packet = block->packets()[i];
			const bool follows = &block->run() == run && block->firstIndex() + i == next;
			run = &block->run();
			next = block->firstIndex() + i + 1;
			const Nanoseconds end = tapeloop::endTimeOf(packet, run->format);
			if (packet.preroll || packet.time >= to || end <= from) {
				continue;
			}
			if (!follows || packet.time > covered + 1ns) {
				return false;
			}
			covered = std::max(covered, end);
		}
	}
	return covered + 1ns >= to;
}

// Audio that comes in packets of any length, in runs that start inside the last packet of the
// one before, right after it or later, some of them with a few packets of priming. It
// remembers every packet, each with its end to the nanosecond, to work out what a GOP needs.
class UnevenAudio {
public:
	struct Packet {
		Place place;
		// The place of the first packet of its block.
		size_t blockStart = 0;
		Nanoseconds time{0};
		Nanoseconds end{0};
		bool preroll = false;
	};

	explicit UnevenAudio(AudioRing &ring) : ring_(ring) {}

	void record(int runs)
	{
		// Priming that fills more than a block.
		recordRun(kStereo, 30, 27);
		for (int i = 0; i < runs; ++i) {
			recordRun(i % 3 == 1 ? kMono : kStereo, 1 + random(60), random(4));
		}
		ring_.startRun(nullptr);
	}

	const std::vector<Packet> &packets() const { return packets_; }

	// Whether a GOP in [from, to) needs a packet: what is heard in it, the packet before in the
	// same run, and the priming of the runs that start in it.
	bool needs(size_t i, Nanoseconds from, Nanoseconds to) const
	{
		const Packet &packet = packets_[i];
		const Nanoseconds start = packet.place.run->start;
		return (packet.preroll ? start >= from && start < to : heard(packet, from, to)) ||
		       (i + 1 < packets_.size() && packets_[i + 1].place.run == packet.place.run &&
			heard(packets_[i + 1], from, to));
	}

	// The first packet that a GOP in [from, to) needs, or how many there are if it needs none.
	size_t firstNeeded(Nanoseconds from, Nanoseconds to) const
	{
		size_t i = 0;
		while (i < packets_.size() && !needs(i, from, to)) {
			++i;
		}
		return i;
	}

	// The first packet of each block with one that a GOP in [from, to) needs.
	std::vector<Place> blocksNeeded(Nanoseconds from, Nanoseconds to) const
	{
		std::vector<Place> result;
		for (size_t i = 0; i < packets_.size(); ++i) {
			const Place first = packets_[packets_[i].blockStart].place;
			if (needs(i, from, to) && (result.empty() || result.back() != first)) {
				result.push_back(first);
			}
		}
		return result;
	}

private:
	static bool heard(const Packet &packet, Nanoseconds from, Nanoseconds to)
	{
		return !packet.preroll && packet.time < to && packet.end > from;
	}

	uint32_t random(uint32_t below) { return static_cast<uint32_t>(random_() % below); }

	void recordRun(const AudioFormat &format, uint32_t count, int64_t priming)
	{
		if (!packets_.empty()) {
			const Packet &last = packets_.back();
			switch (random(3)) {
			case 0:
				next_ = last.time + 1ns +
					Nanoseconds{random(static_cast<uint32_t>((last.end - last.time).count()))};
				break;
			case 1:
				next_ = last.end;
				break;
			default:
				next_ = last.end + Nanoseconds{random(100'000'000)};
			}
		}
		runs_.push_back(runAt(next_, format));
		const AudioRun &run = *runs_.back();
		ring_.startRun(runs_.back());
		int64_t sample = -priming * kPacket;
		for (int64_t i = -priming; i < static_cast<int64_t>(count); ++i) {
			const uint32_t samples = i < 0 ? kPacket : 1 + random(3000);
			const size_t inRun = static_cast<size_t>(i + priming);
			packets_.push_back({{&run, static_cast<int64_t>(inRun) - 1},
					    packets_.size() - inRun % kAudioBlockPackets,
					    run.timeOf(sample),
					    run.timeOf(sample + samples),
					    i < 0});
			REQUIRE(ring_.push(packetAt(run.timeOf(sample), samples, i < 0)));
			sample += samples;
		}
	}

	AudioRing &ring_;
	std::mt19937 random_{7};
	Nanoseconds next_ = kStart;
	std::vector<std::shared_ptr<const AudioRun>> runs_;
	std::vector<Packet> packets_;
};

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

TEST_CASE("AudioRing clips the blocks a range needs")
{
	AudioRing ring;
	Recorder recorder(ring);
	const std::shared_ptr<const AudioRun> run = recorder.record(kStart, 60 * kPacket);
	const Blocks all = allBlocks(ring);
	REQUIRE(all.size() == 3);

	// The blocks start with the priming, the packet 23 of what is heard and the 47.
	const auto timeOf = [&](int64_t packet) {
		return run->timeOf(packet * kPacket);
	};
	const auto firsts = [&](Nanoseconds from, Nanoseconds to) {
		std::vector<uint64_t> indexes;
		for (const auto &block : ring.clip(from, to)) {
			indexes.push_back(block->firstIndex());
		}
		return indexes;
	};
	using Firsts = std::vector<uint64_t>;

	CHECK(firsts(timeOf(24) + 1ms, timeOf(47)) == Firsts{24});
	CHECK(firsts(timeOf(24) + 1ms, timeOf(47) + 1ns) == Firsts{24, 48});
	CHECK(firsts(timeOf(47) - 1ns, timeOf(47)) == Firsts{24});
	CHECK(firsts(timeOf(22), timeOf(23)) == Firsts{0});
	CHECK(firsts(timeOf(48) + 1ms, Nanoseconds::max()) == Firsts{48});
	CHECK(firsts(timeOf(60) + 1ns, Nanoseconds::max()).empty());

	// The first packet of a block needs the last one of the block before.
	CHECK(firsts(timeOf(23), timeOf(23) + 1ns) == Firsts{0, 24});
	CHECK(firsts(timeOf(24) - 2ns, timeOf(47)) == Firsts{0, 24});
	CHECK(firsts(timeOf(47) + 1ms, Nanoseconds::max()) == Firsts{24, 48});

	// Nothing is heard before the run starts, though the priming is timed there.
	CHECK(firsts(Nanoseconds::min(), kStart).empty());
	CHECK(firsts(Nanoseconds::min(), kStart + 1ns) == Firsts{0});
	CHECK(firsts(kStart, timeOf(23)) == Firsts{0});

	CHECK(firsts(timeOf(47), timeOf(47)).empty());
	CHECK(firsts(timeOf(47), timeOf(23)).empty());
	CHECK(firsts(Nanoseconds::max(), Nanoseconds::min()).empty());

	// Blocks that are full are shared, not copied.
	CHECK(ring.clip(timeOf(23), timeOf(47))[1] == all[1]);
}

TEST_CASE("AudioRing clips a block whose end was rounded down")
{
	// The packet before the one at `next` ends at `next` and 1 ns before it by its length.
	AudioRing ring;
	const std::shared_ptr<const AudioRun> run = runAt(kStart);
	ring.startRun(run);
	const Nanoseconds next = run->timeOf(3 * kPacket);
	REQUIRE(ring.push(packetAt(run->timeOf(2 * kPacket))));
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

TEST_CASE("AudioRing clips a packet that outlasts the ones after it")
{
	// Its end is a second after the start of the run, and the others end within 70 ms.
	AudioRing ring;
	const std::shared_ptr<const AudioRun> run = runAt(kStart);
	ring.startRun(run);
	REQUIRE(ring.push(packetAt(kStart, 48000)));
	for (int i = 1; i <= 60; ++i) {
		REQUIRE(ring.push(packetAt(kStart + i * 1ms, 480)));
	}
	REQUIRE(sizesOf(allBlocks(ring)) == std::vector<size_t>{24, 24, 13});

	CHECK(placesIn(ring.clip(kStart + 500ms, kStart + 501ms)) == places(*run, -1, 22));
	CHECK(ring.clip(kStart + 1s + 1ns, kStart + 2s).empty());

	CHECK(heldAfter(ring, kStart + 500ms) == places(*run, -1, 59));
	CHECK(heldAfter(ring, kStart + 1s + 1ns) == places(*run, 47, 59));
}

TEST_CASE("AudioRing clips every block the range needs where runs are short")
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
	CHECK(placesIn(ring.clip(kStart + 2500us, kStart + 2600us)) == places(*first, -1, 0) + places(*second, -1, 0));
	CHECK(placesIn(ring.clip(kStart + 2500us, kStart + 3001us)) == held(ring));
}

TEST_CASE("AudioRing clips all that the slices of a range need and no more")
{
	AudioRing ring;
	UnevenAudio audio(ring);
	audio.record(12);
	const Blocks all = allBlocks(ring);

	// Around where the packets, and with them the blocks and the runs, start and end.
	std::set<Nanoseconds> edges;
	for (const UnevenAudio::Packet &packet : audio.packets()) {
		for (const Nanoseconds edge : {packet.time, packet.end, packet.place.run->start}) {
			edges.insert({edge - 1ns, edge, edge + 1ns});
		}
	}
	const auto same = [](const AudioSlice &a, const AudioSlice &b) {
		return a.endTime == b.endTime && a.byteSize == b.byteSize && a.run() == b.run() &&
		       placesIn(a.blocks) == placesIn(b.blocks) &&
		       std::equal(a.packets.begin(), a.packets.end(), b.packets.begin(), b.packets.end(),
				  [](const EncodedAudioPacket &x, const EncodedAudioPacket &y) {
					  return x.time == y.time && x.samples == y.samples && x.preroll == y.preroll;
				  });
	};
	int different = 0;
	int partsDifferent = 0;
	int lacking = 0;
	int tooMany = 0;
	int heard = 0;
	for (const Nanoseconds from : edges) {
		for (const Nanoseconds length : {1ns, 2ns, 21'333'333ns, 400'000'000ns}) {
			const Nanoseconds to = from + length;
			const Blocks clip = ring.clip(from, to);
			const AudioSlice slice = sliceAudio(clip, from, to);
			different += !same(slice, sliceAudio(all, from, to));
			heard += !slice.empty();
			const Nanoseconds third = length / 3;
			partsDifferent += !same(sliceAudio(clip, from + third, to - third),
						sliceAudio(all, from + third, to - third));

			std::vector<Place> given;
			for (const auto &block : clip) {
				given.push_back({&block->run(), static_cast<int64_t>(block->firstIndex()) - 1});
			}
			const std::vector<Place> needed = audio.blocksNeeded(from, to);
			const std::vector<Place> allowed = audio.blocksNeeded(from - 1ns, to);
			const auto within = [](const std::vector<Place> &some, const std::vector<Place> &others) {
				return std::all_of(some.begin(), some.end(), [&](const Place &place) {
					return std::find(others.begin(), others.end(), place) != others.end();
				});
			};
			lacking += !within(needed, given);
			tooMany += !within(given, allowed);
		}
	}
	CHECK(different == 0);
	CHECK(partsDifferent == 0);
	CHECK(lacking == 0);
	CHECK(tooMany == 0);
	CHECK(heard > 1000);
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
		REQUIRE(ring.push(packetAt(run->timeOf(packet * kPacket - 2112), kPacket, packet < 2)));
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
			REQUIRE(ring.push(packetAt(of.timeOf(packet * kPacket), kPacket, packet < 0)));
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
	REQUIRE(ring.push(packetAt(kStart, 65'535)));
	REQUIRE(ring.push(packetAt(kStart + 2s, 1)));
	REQUIRE(held(ring).size() == 2);
	REQUIRE(ring.stats().refusedPackets == 0);

	const EncodedAudioPacket bad = GENERATE(packetAt(kStart + 3s, 0), packetAt(kStart + 3s, 65'536),
						packetAt(kStart + 3s, std::numeric_limits<uint32_t>::max()),
						packetAt(kStart + 2s), packetAt(kStart + 1s),
						packetAt(Nanoseconds::min()),
						EncodedAudioPacket{{}, kStart + 3s, kPacket, false});
	CAPTURE(bad.time, bad.samples, bad.data.size());
	CHECK_FALSE(ring.push(bad));
	CHECK(held(ring).size() == 2);
	CHECK(ring.stats().refusedPackets == 1);

	// A good one would leave a hole behind it.
	CHECK_FALSE(ring.push(packetAt(kStart + 4s)));
	CHECK(held(ring).size() == 2);
	CHECK(ring.stats().refusedPackets == 2);
	CHECK(ring.stats().runs == 1);

	// The times of another run have nothing to do with those of the last.
	const std::shared_ptr<const AudioRun> next = runAt(kStart + 3s);
	ring.startRun(next);
	CHECK(ring.push(packetAt(kStart + 1s, kPacket, true)));
	CHECK(ring.push(packetAt(kStart + 3s)));
	CHECK(held(ring) == places(*run, -1, 0) + places(*next, -1, 0));
	CHECK(ring.stats().refusedPackets == 2);
	CHECK(ring.stats().runs == 2);
}

TEST_CASE("AudioRing refuses packets while no run is open")
{
	AudioRing ring;
	CHECK_FALSE(ring.push(packetAt(kStart)));
	CHECK(ring.stats().refusedPackets == 1);

	const std::shared_ptr<const AudioRun> run = runAt(kStart);
	ring.startRun(run);
	CHECK(ring.push(packetAt(kStart)));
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
	CHECK_FALSE(ring.push(packetAt(kStart + 1s)));
	CHECK(held(ring) == places(*run, -1, -1));
	CHECK(ring.stats().refusedPackets == 2);

	const std::shared_ptr<const AudioRun> next = runAt(kStart + 1s);
	ring.startRun(next);
	CHECK(ring.push(packetAt(kStart + 1s)));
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
	CHECK_FALSE(ring.push(packetAt(run->timeOf(69 * kPacket))));
	CHECK(ring.stats().refusedPackets == 1);
	ring.clear();
	CHECK(ring.stats().refusedPackets == 0);
	CHECK_FALSE(ring.push(packetAt(run->timeOf(70 * kPacket))));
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

TEST_CASE("AudioRing says which blocks it holds")
{
	AudioRing ring;
	Recorder recorder(ring);
	const std::shared_ptr<const AudioRun> run = recorder.start(kStart);
	recorder.encode(60 * kPacket);
	const Blocks blocks = allBlocks(ring);
	REQUIRE(sizesOf(blocks) == std::vector<size_t>{24, 24, 11});
	CHECK(ring.holds(*blocks[0]));
	CHECK(ring.holds(*blocks[1]));
	CHECK_FALSE(ring.holds(*blocks[2]));

	SECTION("not those of another ring")
	{
		AudioRing other;
		Recorder(other).record(kStart, 60 * kPacket);
		for (const auto &block : allBlocks(other)) {
			CHECK_FALSE(ring.holds(*block));
		}
	}
	SECTION("the one being filled once it is full")
	{
		recorder.encode(24 * kPacket);
		CHECK_FALSE(ring.holds(*blocks[2]));
		CHECK(ring.holds(*allBlocks(ring)[2]));
	}
	SECTION("none that was let go of")
	{
		ring.evict(run->timeOf(30 * kPacket), kStart + 1h);
		CHECK_FALSE(ring.holds(*blocks[0]));
		CHECK(ring.holds(*blocks[1]));
	}
	SECTION("none that another run cut short")
	{
		recorder.start(run->timeOf(30 * kPacket));
		REQUIRE(sizesOf(allBlocks(ring)) == std::vector<size_t>{24, 7});
		CHECK(ring.holds(*blocks[0]));
		CHECK_FALSE(ring.holds(*blocks[1]));
		CHECK(ring.holds(*allBlocks(ring)[1]));
	}
	SECTION("none after a clear")
	{
		ring.clear();
		CHECK_FALSE(ring.holds(*blocks[0]));
		CHECK_FALSE(ring.holds(*blocks[1]));
	}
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
			if (!ring_.push(packet)) {
				++refused;
			}
			// The first packet of a block seals the one before it.
			size_t &most = packets_++ % kAudioBlockPackets == 0 ? sealing : appending;
			most = std::max(most, counter.count());
		}

		size_t sealing = 0;
		size_t appending = 0;
		size_t refused = 0;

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
	CHECK(sink.refused == 0);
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

TEST_CASE("The earliest start is that of the oldest GOP any buffer holds")
{
	using Starts = std::vector<std::optional<Nanoseconds>>;
	CHECK(earliestStart({}) == std::nullopt);
	CHECK(earliestStart(Starts{std::nullopt, std::nullopt}) == std::nullopt);
	CHECK(earliestStart(Starts{std::nullopt, 3s, std::nullopt, 2s, 4s}) == 2s);
	CHECK(earliestStart(Starts{0ns, std::nullopt}) == 0ns);
	CHECK(earliestStart(Starts{Nanoseconds::max(), Nanoseconds::min()}) == Nanoseconds::min());
}

TEST_CASE("AudioRing keeps the pre-roll of the oldest GOP to the packet")
{
	AudioRing ring;
	Recorder recorder(ring);
	const std::shared_ptr<const AudioRun> run = recorder.record(kStart, 60 * kPacket);
	const std::shared_ptr<const AudioRun> later = recorder.start(kStart + 10s);
	recorder.encode(5 * kPacket);
	const std::vector<Place> last = places(*later, -1, 2);
	const auto timeOf = [&](int64_t packet) {
		return run->timeOf(packet * kPacket);
	};
	REQUIRE(sizesOf(allBlocks(ring)) == std::vector<size_t>{24, 24, 13, 4});

	// The first block ends with the packet 22 of what is heard and the second with the 46.
	CHECK(heldAfter(ring, Nanoseconds::min()) == places(*run, -1, 59) + last);
	CHECK(heldAfter(ring, timeOf(23)) == places(*run, -1, 59) + last);
	CHECK(heldAfter(ring, timeOf(24) - 1ns) == places(*run, -1, 59) + last);
	CHECK(heldAfter(ring, timeOf(24) + 1ns) == places(*run, 23, 59) + last);
	CHECK(consistent(ring, 24));
	// What went does not come back.
	CHECK(heldAfter(ring, kStart) == places(*run, 23, 59) + last);
	CHECK(heldAfter(ring, timeOf(48) - 1ns) == places(*run, 23, 59) + last);
	CHECK(heldAfter(ring, timeOf(48) + 1ns) == places(*run, 47, 59) + last);
	// The run is over, so nothing needs its last packet once it has been heard.
	CHECK(heldAfter(ring, timeOf(60) - 1ns) == places(*run, 47, 59) + last);
	CHECK(heldAfter(ring, timeOf(60) + 1ns) == last);
	// The packet after a full block can be in the one being filled.
	recorder.encode(30 * kPacket);
	CHECK(heldAfter(ring, later->timeOf(24 * kPacket) - 1ns) == places(*later, -1, 32));
	CHECK(heldAfter(ring, later->timeOf(24 * kPacket) + 1ns) == places(*later, 23, 32));
	CHECK(heldAfter(ring, Nanoseconds::max()).empty());
}

TEST_CASE("AudioRing keeps what every later GOP needs and nothing older")
{
	AudioRing ring;
	UnevenAudio audio(ring);
	audio.record(12);
	const std::vector<UnevenAudio::Packet> &packets = audio.packets();
	REQUIRE(ring.stats().packetCount == packets.size());
	REQUIRE(ring.stats().refusedPackets == 0);

	std::set<Nanoseconds> starts;
	for (const UnevenAudio::Packet &packet : packets) {
		for (const Nanoseconds edge : {packet.time, packet.end, packet.place.run->start}) {
			starts.insert({edge - 1ns, edge, edge + 1ns});
		}
	}
	// What the GOPs that start at each time, or later, need: a frame long, half a second, or
	// far longer.
	std::map<Nanoseconds, size_t> needed;
	size_t first = packets.size();
	for (auto start = starts.rbegin(); start != starts.rend(); ++start) {
		for (const Nanoseconds length : {Nanoseconds{16'666'666}, Nanoseconds{500ms}, Nanoseconds{1h}}) {
			first = std::min(first, audio.firstNeeded(*start, *start + length));
		}
		needed[*start] = first;
	}
	const auto blockStart = [&](size_t packet) {
		return packet == packets.size() ? packet : packets[packet].blockStart;
	};

	size_t tooFew = 0;
	size_t tooMany = 0;
	size_t wrong = 0;
	for (const Nanoseconds start : starts) {
		const std::vector<Place> places = heldAfter(ring, start);
		const size_t gone = packets.size() - places.size();
		if (gone > blockStart(needed[start])) {
			++tooFew;
		}
		// An end can be 1 ns early, so what is no longer needed can stay for 1 ns.
		if (gone < blockStart(needed.lower_bound(start - 1ns)->second)) {
			++tooMany;
		}
		for (size_t i = 0; i < places.size(); ++i) {
			if (places[i] != packets[gone + i].place) {
				++wrong;
			}
		}
	}
	CHECK(tooFew == 0);
	CHECK(tooMany == 0);
	CHECK(wrong == 0);
	CHECK(held(ring).empty());
}

TEST_CASE("AudioRing keeps the block being filled while its run can go on")
{
	AudioRing ring;
	const std::shared_ptr<const AudioRun> run = runAt(kStart, kMono);
	ring.startRun(run);
	const int64_t priming = GENERATE(0, 1);
	// With two and no priming, both the end of the block and that of the longest packet after
	// it are rounded down.
	const int64_t count = GENERATE(1, 2, 24);
	for (int64_t packet = -priming; packet < count - priming; ++packet) {
		REQUIRE(ring.push(packetAt(run->timeOf(packet * kPacket), kPacket, packet < 0)));
	}
	const std::vector<Place> all = places(*run, -1, count - 2);
	REQUIRE(held(ring) == all);
	const int64_t end = (count - priming) * kPacket;
	const Nanoseconds longest = run->timeOf(end + 65'535);

	SECTION("a packet of any length can come, and needs the one before it")
	{
		CHECK(heldAfter(ring, longest - 1ns) == all);
		CHECK(ring.push(packetAt(run->timeOf(end), 65'535)));
		CHECK(heldAfter(ring, longest - 1ns).size() >= 2);
		CHECK(goneBefore(ring) == 0);
	}
	SECTION("audio stopped, and then the run goes on")
	{
		CHECK(heldAfter(ring, longest + 3ns).empty());
		const AudioRingStats stats = ring.stats();
		CHECK(stats.bytes == 0);
		CHECK(stats.blockCount == 0);
		CHECK(stats.configBytes == 0);
		CHECK(stats.runs == 1);

		// Its times and its count do too.
		CHECK(ring.push(packetAt(run->timeOf(end))));
		CHECK(held(ring) == places(*run, count - 1, count - 1));
		CHECK(goneBefore(ring) == count);
		CHECK(heldAfter(ring, longest + 1s).empty());
		CHECK_FALSE(ring.push(packetAt(run->timeOf(end))));
		CHECK(ring.stats().refusedPackets == 1);
	}
	SECTION("no other packet of the run is taken")
	{
		REQUIRE_FALSE(ring.push(packetAt(kStart - 1h)));
		REQUIRE(ring.stats().refusedPackets == 1);
		CHECK(heldAfter(ring, std::max(run->timeOf(end) - 1ns, kStart)) == all);
		CHECK(heldAfter(ring, std::max(run->timeOf(end), kStart) + 1ns).empty());
	}
}

TEST_CASE("AudioRing keeps the last seconds of audio whatever the buffers hold")
{
	AudioRing ring;
	Recorder recorder(ring);
	const std::shared_ptr<const AudioRun> run = recorder.start(kStart);
	recorder.encode(1000 * kPacket);
	// Its 998 packets last 21.3 s.
	const Nanoseconds now = run->timeOf(997 * kPacket);

	SECTION("no buffer holds anything")
	{
		ring.evict(std::nullopt, now);
		CHECK(startsAt(ring, now - 5s));
		// The first GOP comes, from before what the clock alone would keep.
		ring.evict(now - 4500ms, now + 1s);
		CHECK(startsAt(ring, now - 4500ms));
	}
	SECTION("a GOP older than the oldest one can still come")
	{
		ring.evict(now - 100ms, now);
		CHECK(startsAt(ring, now - 5s));
		ring.evict(now + 1h, now);
		CHECK(startsAt(ring, now - 5s));
	}
	SECTION("a buffer holds older video")
	{
		ring.evict(now - 7s, now);
		CHECK(startsAt(ring, now - 7s));
		// It goes, and audio with it.
		ring.evict(std::nullopt, now);
		CHECK(startsAt(ring, now - 5s));
	}
	SECTION("the source stops giving audio")
	{
		ring.evict(std::nullopt, now + 6s);
		CHECK(goneBefore(ring) == 41 * 24);
		ring.evict(std::nullopt, now + 7s);
		CHECK(held(ring).empty());
	}
	SECTION("any time")
	{
		ring.evict(std::nullopt, Nanoseconds::min());
		ring.evict(Nanoseconds::min(), Nanoseconds::max());
		CHECK(goneBefore(ring) == 0);
		ring.evict(std::nullopt, Nanoseconds::max());
		CHECK(held(ring).empty());

		// The longest packet after this one would end past the last time there is.
		const std::shared_ptr<const AudioRun> last = runAt(Nanoseconds::max() - 6s, {8000, 2, 2});
		ring.startRun(last);
		REQUIRE(ring.push(packetAt(last->start)));
		ring.evict(std::nullopt, Nanoseconds::max());
		CHECK(held(ring).size() == 1);
	}
}

TEST_CASE("AudioRing keeps a packet that ends after the last time there is")
{
	constexpr Nanoseconds kEnd = Nanoseconds::max();
	AudioRing ring;
	const std::shared_ptr<const AudioRun> run = runAt(kEnd - 6s);
	ring.startRun(run);

	SECTION("as the last of many")
	{
		// They last 6.016 s, and the last starts 5 ms before the end.
		for (int64_t packet = 0; packet < 282; ++packet) {
			REQUIRE(ring.push(packetAt(run->timeOf(packet * kPacket))));
		}
		CHECK(ring.clip(kEnd - 1ms, kEnd).size() == 1);
		ring.evict(std::nullopt, kEnd);
		CHECK(goneBefore(ring) == 24);
		CHECK(ring.clip(kEnd - 1ms, kEnd).size() == 1);
	}
	SECTION("as the only one")
	{
		// The time the next one could start at is past the end too.
		REQUIRE(ring.push(packetAt(kEnd - 1ms)));
		ring.evict(std::nullopt, kEnd);
		CHECK(ring.stats().packetCount == 1);
		CHECK(ring.clip(kEnd - 1ms, kEnd).size() == 1);
	}
}

TEST_CASE("AudioRing follows the oldest GOP of the buffers")
{
	// Two buffers with GOPs of half a second and their own windows, and the audio beside them,
	// which is evicted ten times a second.
	SyntheticEncoder::Config config;
	config.keyframeSize = 200;
	config.frameSize = 50;
	config.origin = kStart;
	SyntheticEncoder video(config);
	SourceBufferConfig bufferConfig;
	bufferConfig.frameDuration = video.frameDuration();
	bufferConfig.maxBytes = std::numeric_limits<size_t>::max();
	bufferConfig.window = 10s;
	SourceBuffer shorter(bufferConfig);
	bufferConfig.window = 30s;
	SourceBuffer longer(bufferConfig);

	AudioRing ring;
	Recorder recorder(ring);
	recorder.start(kStart);
	bool filming = true;
	bool sounding = true;
	const auto evict = [&] {
		const Nanoseconds now = video.timeOf(video.nextFrame());
		const std::array starts{shorter.oldestStart(), longer.oldestStart()};
		ring.evict(earliestStart(starts), now);
	};
	const auto play = [&](Nanoseconds length) {
		for (const Nanoseconds end = video.timeOf(video.nextFrame()) + length;
		     video.timeOf(video.nextFrame()) < end;) {
			const EncodedPacket frame = video.next();
			if (filming) {
				shorter.push(frame);
				longer.push(frame);
			}
			if (sounding) {
				recorder.encode(800);
			}
			if (video.nextFrame() % 6 == 0) {
				evict();
			}
		}
	};

	play(8s);
	CHECK(startsAt(ring, kStart));
	play(40s);
	REQUIRE(longer.oldestStart() == kStart + 17500ms);
	REQUIRE(shorter.oldestStart() == kStart + 37500ms);
	CHECK(startsAt(ring, longer.oldestStart()));
	CHECK(consistent(ring, goneBefore(ring)));
	// The last GOP is still being filmed, and the encoder holds back some of its audio.
	const Clip filmed = longer.clip(Nanoseconds::min(), kStart + 47400ms);
	REQUIRE(filmed.gops().size() == 60);
	CHECK(std::all_of(filmed.gops().begin(), filmed.gops().end(),
			  [&](const auto &gop) { return covers(ring, *gop); }));

	SECTION("the longest one is cleared")
	{
		longer.clear();
		evict();
		CHECK(startsAt(ring, shorter.oldestStart()));
		shorter.clear();
		evict();
		CHECK(startsAt(ring, kStart + 43s));
		// They go on from the next keyframe, and audio grows with them again.
		play(20s);
		REQUIRE(longer.oldestStart() == kStart + 48s);
		CHECK(startsAt(ring, kStart + 48s));
	}
	SECTION("the longest one is left with fewer bytes than its window needs")
	{
		longer.setByteBudget(30 * (200 + 29 * 50));
		play(1s);
		REQUIRE(longer.oldestStart() > kStart + 30s);
		CHECK(startsAt(ring, longer.oldestStart()));
	}
	SECTION("video stops and expires")
	{
		filming = false;
		play(9s);
		CHECK(startsAt(ring, longer.oldestStart()));
		const Nanoseconds now = video.timeOf(video.nextFrame());
		shorter.expire(now);
		longer.expire(now);
		evict();
		REQUIRE(longer.oldestStart() == kStart + 27s);
		CHECK(startsAt(ring, kStart + 27s));
		shorter.expire(now + 1h);
		longer.expire(now + 1h);
		evict();
		CHECK(startsAt(ring, now - 5s));
		play(60s);
		CHECK(startsAt(ring, now + 55s));
	}
	SECTION("audio stops")
	{
		sounding = false;
		play(29s);
		CHECK(startsAt(ring, longer.oldestStart()));
		CHECK(consistent(ring, goneBefore(ring)));
		play(3s);
		CHECK(held(ring).empty());
		CHECK(ring.stats().bytes == 0);
	}
	CHECK(ring.stats().refusedPackets == 0);
}

TEST_CASE("AudioRing says how far its audio goes")
{
	AudioRing ring;
	Recorder recorder(ring);
	CHECK(ring.reach().until == Nanoseconds::min());

	// The end of the last packet, which comes two packets after its audio.
	const std::shared_ptr<const AudioRun> run = recorder.start(kStart);
	CHECK(ring.reach().until == Nanoseconds::min());
	recorder.encode(2 * kPacket);
	recorder.encode(2 * kPacket);
	CHECK(ring.reach().until == run->timeOf(2 * kPacket));
	recorder.encode(2 * kAudioBlockPackets * kPacket);
	recorder.finish();
	const Nanoseconds end = run->timeOf((2 * kAudioBlockPackets + 4) * kPacket);
	CHECK(ring.reach().until == end);

	SECTION("What is refused or let go of does not change it")
	{
		CHECK_FALSE(ring.push({}));
		ring.evict(std::nullopt, end + 1h);
		CHECK(ring.stats().packetCount == 0);
		CHECK(ring.reach().until == end);
	}
	SECTION("A run that starts later only moves it with its packets")
	{
		recorder.start(end + 1s);
		CHECK(ring.reach().until == end);
		recorder.encode(2 * kPacket);
		CHECK(ring.reach().until == end + 1s);
	}
	SECTION("A run that starts earlier takes it back to its start")
	{
		recorder.start(kStart + 10ms);
		CHECK(ring.reach().until == kStart + 10ms);
		recorder.encode(4 * kPacket);
		CHECK(ring.reach().until == recorder.encoder.run()->timeOf(2 * kPacket));
	}
	SECTION("Without a run it stays")
	{
		ring.startRun(nullptr);
		CHECK(ring.reach().until == end);
	}
	SECTION("It starts again when the ring is cleared")
	{
		ring.expectMore(true);
		ring.clear();
		CHECK(ring.reach().until == Nanoseconds::min());
		CHECK(ring.reach().more);
	}
}

TEST_CASE("AudioRing expects more audio when it is told to")
{
	AudioRing ring;
	CHECK_FALSE(ring.reach().more);
	ring.expectMore(true);
	CHECK(ring.reach().more);
	ring.expectMore(false);
	CHECK_FALSE(ring.reach().more);
}

TEST_CASE("AudioRing evicts without allocating")
{
	if (!tapeloop::test::kAllocationHooks) {
		SKIP("operator new cannot be replaced under this sanitizer");
	}

	LiveBytes live;
	AudioRing ring;
	Recorder recorder(ring);
	recorder.encoder.packetSize = 10'000;
	const std::shared_ptr<const AudioRun> run = recorder.start(kStart);
	recorder.encode(100 * kPacket);
	REQUIRE(ring.stats().bytes == 990'000);

	size_t allocations = 0;
	const auto evict = [&](Nanoseconds oldestStart, Nanoseconds now) {
		const AllocationCounter counter;
		ring.evict(oldestStart, now);
		allocations += counter.count();
	};
	evict(kStart, kStart + 10s);
	CHECK(ring.stats().blockCount == 5);
	evict(run->timeOf(50 * kPacket), kStart + 10s);
	CHECK(ring.stats().blockCount == 3);
	CHECK(live.bytes() < 900'000);
	// The buffer of the block being filled goes too, or it would stay for as long as there is
	// no audio.
	evict(kStart + 10s, kStart + 20s);
	CHECK(ring.stats().blockCount == 0);
	CHECK(live.bytes() < 50'000);
	if (tapeloop::test::kExactAllocationCounts) {
		CHECK(allocations == 0);
	}
}

TEST_CASE("AudioRing clears without allocating")
{
	if (!tapeloop::test::kAllocationHooks) {
		SKIP("operator new cannot be replaced under this sanitizer");
	}

	LiveBytes live;
	AudioRing ring;
	STATIC_CHECK(noexcept(ring.clear()));
	Recorder recorder(ring);
	recorder.encoder.packetSize = 10'000;
	recorder.start(kStart);
	recorder.encode(100 * kPacket);
	REQUIRE(ring.stats().blockCount == 5);
	REQUIRE(live.bytes() > 990'000);

	size_t allocations = 0;
	{
		const AllocationCounter counter;
		ring.clear();
		allocations = counter.count();
	}
	CHECK(ring.stats().blockCount == 0);
	// The buffer of the block being filled goes too.
	CHECK(live.bytes() < 50'000);
	if (tapeloop::test::kExactAllocationCounts) {
		CHECK(allocations == 0);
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
			REQUIRE(ring.push(packetAt(run->timeOf(packet * kPacket))));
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
	SECTION("when no GOP needs it")
	{
		ring.evict(kStart + 1s, kStart + 6s);
		CHECK(freed == 1);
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
		bool kept = false;
		bool failed = false;
		{
			AllocationFailure failure(failures);
			try {
				kept = ring.push(packet);
			} catch (const std::bad_alloc &) {
				failed = true;
			}
			triggered = failure.triggered();
		}
		REQUIRE(failed == triggered);
		CHECK(kept != failed);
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
		CHECK_FALSE(ring.push(packet));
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
	std::atomic<size_t> refused{0};
	std::atomic<int> failures{0};
	std::atomic<int> wholeRead{0};
	std::atomic<int> recentRead{0};

	// Blocks that touch have no hole between them, and what is heard is in order.
	const auto check = [&](const Blocks &blocks, std::atomic<int> &read) {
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
		read += blocks.empty() ? 0 : 1;
	};

	// A busy machine can finish all the pushes before a reader has started.
	const auto waitForReaders = [&] {
		const auto limit = std::chrono::steady_clock::now() + 10s;
		while ((wholeRead == 0 || recentRead == 0) && std::chrono::steady_clock::now() < limit) {
			std::this_thread::yield();
		}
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
			// The last second leaves out the newest packet, and the first run has no other.
			if (run == 1) {
				waitForReaders();
			}
			if (run % 250 == 249) {
				ring.clear();
			}
		}
		refused += sink.refused;
		done = true;
	});
	std::thread whole([&] {
		while (!done) {
			check(ring.clip(Nanoseconds::min(), Nanoseconds::max()), wholeRead);
		}
	});
	std::thread recent([&] {
		while (!done) {
			const AudioRingStats stats = ring.stats();
			if (stats.blockCount > stats.packetCount || stats.packetCount * 64 != stats.bytes) {
				++failures;
			}
			check(ring.clip(stats.newestTime - 1s, stats.newestTime), recentRead);
		}
	});

	producer.join();
	whole.join();
	recent.join();

	CHECK(failures == 0);
	CHECK(wholeRead > 0);
	CHECK(recentRead > 0);
	CHECK(refused == 0);
	CHECK(ring.stats().refusedPackets == 0);
	CHECK(ring.stats().runs == 100);
}

TEST_CASE("AudioRing keeps the audio of every GOP held while the buffers go on")
{
	// Two encoders, the audio thread and a poll that evicts, each up to a second of the
	// source's time ahead of the others.
	constexpr Nanoseconds kLength = 600s;
	constexpr Nanoseconds kStep = 100ms;
	std::array<std::atomic<int64_t>, 3> reached{};
	std::atomic<int> failures{0};
	std::atomic<int> gopsRead{0};
	const auto slowest = [&] {
		return Nanoseconds{std::min({reached[0].load(), reached[1].load(), reached[2].load()})};
	};
	const auto fastest = [&] {
		return Nanoseconds{std::max({reached[0].load(), reached[1].load(), reached[2].load()})};
	};
	// Runs `advance` for each step of the source's time.
	const auto inStep = [&](size_t who, const auto &advance) {
		for (Nanoseconds time{0}; time < kLength; time += kStep) {
			while (time > slowest() + 1s) {
				std::this_thread::yield();
			}
			advance(time + kStep);
			reached[who] = (time + kStep).count();
		}
	};

	SyntheticEncoder::Config config;
	config.keyframeSize = 200;
	config.frameSize = 50;
	config.origin = kStart;
	SourceBufferConfig bufferConfig;
	bufferConfig.frameDuration = SyntheticEncoder(config).frameDuration();
	bufferConfig.maxBytes = std::numeric_limits<size_t>::max();
	bufferConfig.window = 2s;
	SourceBuffer first(bufferConfig);
	bufferConfig.window = 12s;
	SourceBuffer second(bufferConfig);
	AudioRing ring;

	const auto film = [&](size_t who, SourceBuffer &buffer, int64_t clearEvery) {
		SyntheticEncoder video(config);
		inStep(who, [&](Nanoseconds until) {
			while (video.timeOf(video.nextFrame()) < kStart + until) {
				buffer.push(video.next());
			}
			if (until / kStep % clearEvery == 0) {
				buffer.clear();
			}
		});
	};
	std::thread firstVideo([&] { film(0, first, 170); });
	std::thread secondVideo([&] { film(1, second, 530); });
	std::thread audio([&] {
		RingSink sink(ring);
		FakeAudioEncoder encoder;
		encoder.packetSize = 64;
		inStep(2, [&](Nanoseconds until) {
			// A run every three seconds, each with its priming inside the one before.
			if ((until - kStep) % 3s == 0ns) {
				encoder.finish(sink);
				if (encoder.start(kStereo, kStart + until - kStep) != AudioEncodeStatus::Ok) {
					++failures;
				}
				ring.startRun(encoder.run());
			}
			if (encodeSilence(encoder, 4800, sink) != AudioEncodeStatus::Ok) {
				++failures;
			}
		});
	});
	const auto evict = [&] {
		const Nanoseconds now = kStart + fastest();
		const std::array starts{first.oldestStart(), second.oldestStart()};
		ring.evict(earliestStart(starts), now);
	};
	std::thread poll([&] {
		do {
			evict();

			// The audio thread holds back up to three packets.
			const Nanoseconds complete = kStart + Nanoseconds{reached[2].load()} - 64ms;
			for (const SourceBuffer *buffer : {&first, &second}) {
				const Clip clip = buffer->clip(Nanoseconds::min(), Nanoseconds::max());
				for (const auto &gop : clip.gops()) {
					if (gop->endTime() > complete) {
						continue;
					}
					if (!covers(ring, *gop)) {
						++failures;
					}
					++gopsRead;
				}
			}
		} while (slowest() < kLength);
	});

	firstVideo.join();
	secondVideo.join();
	audio.join();
	poll.join();
	CHECK(failures == 0);
	CHECK(gopsRead > 0);
	CHECK(ring.stats().refusedPackets == 0);
	evict();
	// Thirteen seconds of audio at the most, in blocks of half a second.
	CHECK(ring.stats().packetCount < 1000);
}
