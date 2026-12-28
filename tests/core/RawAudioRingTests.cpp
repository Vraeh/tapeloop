// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "core/RawAudioRing.hpp"

#include "AllocationCounter.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <limits>
#include <optional>
#include <random>
#include <set>
#include <span>
#include <stdexcept>
#include <thread>
#include <utility>
#include <vector>

using namespace std::chrono_literals;
using tapeloop::AudioFormat;
using tapeloop::CapturedAudio;
using tapeloop::Nanoseconds;
using tapeloop::RawAudioPacket;
using tapeloop::RawAudioRing;

namespace {

constexpr uint32_t kUint32Max = std::numeric_limits<uint32_t>::max();
constexpr size_t kMaxChannels = 8;

// 200 frames of two channels, small enough to fill and to wrap often.
constexpr AudioFormat kSmall{100, 2, 2};

// Tells apart the samples of every packet, frame and channel near each other. A float holds
// these whole numbers exactly.
float sampleOf(uint64_t packet, uint64_t frame, uint64_t channel)
{
	return static_cast<float>((packet * 8191 + frame * 8 + channel) % 16'000'000);
}

uint32_t below(uint32_t limit, std::mt19937 &random)
{
	return static_cast<uint32_t>(random() % limit);
}

// Pushes numbered packets with samples of their own, from blocks that are exactly as long
// as the packet, so that a read past them is out of bounds.
class Writer {
public:
	explicit Writer(RawAudioRing &ring) : ring_(ring) {}

	void push(uint32_t frames)
	{
		std::array<const uint8_t *, kMaxChannels> planes{};
		const size_t channels = ring_.format().channels;
		for (size_t channel = 0; channel < channels; ++channel) {
			std::vector<float> &plane = planes_[channel];
			plane = std::vector<float>(frames);
			for (uint32_t frame = 0; frame < frames; ++frame) {
				plane[frame] = sampleOf(next_, frame, channel);
			}
			planes[channel] = reinterpret_cast<const uint8_t *>(plane.data());
		}
		pushPlanes(frames, std::span(planes).first(channels));
	}

	void pushPlanes(uint32_t frames, std::span<const uint8_t *const> planes)
	{
		CapturedAudio packet;
		packet.frames = frames;
		packet.rawTime = next_++;
		ring_.push(packet, planes);
	}

	// The number the next packet gets, as its raw time.
	uint64_t next() const { return next_; }

private:
	RawAudioRing &ring_;
	std::array<std::vector<float>, kMaxChannels> planes_;
	uint64_t next_ = 0;
};

// Whether the oldest packet has all its samples, each where it belongs.
bool hasItsSamples(const RawAudioRing &ring, const CapturedAudio &packet)
{
	std::vector<float> samples(packet.frames);
	for (uint32_t channel = 0; channel < ring.format().channels; ++channel) {
		std::ranges::fill(samples, -1.0F);
		if (ring.copySamples(channel, 0, samples) != packet.frames) {
			return false;
		}
		for (uint32_t frame = 0; frame < packet.frames; ++frame) {
			if (samples[frame] != sampleOf(packet.rawTime, frame, channel)) {
				return false;
			}
		}
	}
	return true;
}

// Takes the oldest packet out, which has to be there with its samples.
CapturedAudio takeWhole(RawAudioRing &ring)
{
	const RawAudioPacket *packet = ring.front();
	REQUIRE(packet != nullptr);
	CHECK_FALSE(packet->samplesLost);
	const CapturedAudio captured = packet->captured;
	CHECK(hasItsSamples(ring, captured));
	ring.pop();
	return captured;
}

// Takes the oldest packet out, which has to be there without its samples.
CapturedAudio takeWithoutSamples(RawAudioRing &ring)
{
	const RawAudioPacket *packet = ring.front();
	REQUIRE(packet != nullptr);
	CHECK(packet->samplesLost);
	const CapturedAudio captured = packet->captured;
	std::array<float, 4> samples{};
	CHECK(ring.copySamples(0, 0, samples) == 0);
	ring.pop();
	return captured;
}

} // namespace

TEST_CASE("The raw ring gives back a packet as it was captured")
{
	const AudioFormat stereo{48000, 2, 2};
	RawAudioRing ring(stereo);
	CHECK(ring.front() == nullptr);

	const std::array<float, 3> left{0.25F, -0.5F, 1.5F};
	const std::array<float, 3> right{-0.125F, 0.0F, std::numeric_limits<float>::denorm_min()};
	const std::array planes{reinterpret_cast<const uint8_t *>(left.data()),
				reinterpret_cast<const uint8_t *>(right.data())};
	CapturedAudio packet;
	packet.frames = 3;
	packet.rawTime = std::numeric_limits<uint64_t>::max();
	packet.arrival = 5s;
	packet.syncOffset = -20ms;
	packet.bufferStart = 4s;
	ring.push(packet, planes);

	const RawAudioPacket *front = ring.front();
	REQUIRE(front != nullptr);
	CHECK_FALSE(front->samplesLost);
	CHECK(front->captured.format == stereo);
	CHECK(front->captured.frames == 3);
	CHECK(front->captured.rawTime == packet.rawTime);
	CHECK(front->captured.arrival == 5s);
	CHECK(front->captured.syncOffset == -20ms);
	CHECK(front->captured.bufferStart == 4s);

	std::array<float, 3> samples{};
	CHECK(ring.copySamples(0, 0, samples) == 3);
	CHECK(samples == left);
	CHECK(ring.copySamples(1, 0, samples) == 3);
	CHECK(samples == right);

	// It stays until it is let go of.
	CHECK(ring.front() == front);
	ring.pop();
	CHECK(ring.front() == nullptr);
	ring.pop();
	CHECK(ring.front() == nullptr);
	CHECK(ring.losses().samples == 0);
	CHECK(ring.losses().packets == 0);
}

TEST_CASE("The raw ring sets the format of its packets")
{
	RawAudioRing ring(kSmall);
	CapturedAudio packet;
	packet.format = {48000, 8, 8};
	packet.source = 77;
	ring.push(packet, {});
	REQUIRE(ring.front() != nullptr);
	CHECK(ring.front()->captured.format == kSmall);
	CHECK(ring.front()->captured.source == 0);
}

TEST_CASE("Packets and samples come back in order as the raw ring wraps")
{
	const AudioFormat format =
		GENERATE(AudioFormat{100, 1, 1}, kSmall, AudioFormat{100, 6, 6}, AudioFormat{100, 8, 8});
	RawAudioRing ring(format);
	Writer writer(ring);
	// 7 frames do not divide the 200 of the ring, so the wrap falls inside a packet at every
	// place, and the packets go round their own ring twice.
	constexpr uint64_t kAhead = 5;
	for (uint64_t i = 0; i < kAhead; ++i) {
		writer.push(7);
	}
	for (uint64_t i = 0; i < 2 * RawAudioRing::kPacketCapacity; ++i) {
		writer.push(7);
		const CapturedAudio packet = takeWhole(ring);
		REQUIRE(packet.rawTime == i);
		REQUIRE(packet.frames == 7);
	}
	for (uint64_t i = 0; i < kAhead; ++i) {
		takeWhole(ring);
	}
	CHECK(ring.front() == nullptr);
	CHECK(ring.losses().samples == 0);
}

TEST_CASE("A packet that fills the raw ring to the last frame fits, one frame more does not")
{
	// Where the ring starts writing.
	const uint32_t before = GENERATE(0U, 1U, 199U, 200U);
	RawAudioRing ring(kSmall);
	REQUIRE(ring.frameCapacity() == 200);
	Writer writer(ring);
	writer.push(before);
	takeWhole(ring);

	writer.push(150);
	writer.push(51);
	writer.push(50);
	writer.push(1);
	CHECK(ring.losses().samples == 2);
	CHECK(ring.losses().packets == 0);

	const CapturedAudio first = takeWhole(ring);
	CHECK(first.frames == 150);
	const CapturedAudio lost = takeWithoutSamples(ring);
	CHECK(lost.frames == 51);
	CHECK(lost.rawTime == first.rawTime + 1);
	const CapturedAudio smaller = takeWhole(ring);
	CHECK(smaller.frames == 50);
	takeWithoutSamples(ring);

	// Lost samples took no room, so the ring takes its two seconds again.
	writer.push(200);
	CHECK(takeWhole(ring).source == first.source);
	CHECK(lost.source == first.source);
	CHECK(ring.front() == nullptr);
	CHECK(ring.losses().samples == 2);
}

TEST_CASE("The raw ring has room again for each packet let go of")
{
	RawAudioRing ring(kSmall);
	Writer writer(ring);
	writer.push(100);
	writer.push(100);
	writer.push(1);
	ring.pop();
	writer.push(101);
	writer.push(100);
	CHECK(ring.losses().samples == 2);

	CHECK(takeWhole(ring).rawTime == 1);
	CHECK(takeWithoutSamples(ring).rawTime == 2);
	CHECK(takeWithoutSamples(ring).rawTime == 3);
	CHECK(takeWhole(ring).rawTime == 4);
	CHECK(ring.front() == nullptr);
}

TEST_CASE("Packets outlast the samples of the raw ring by far")
{
	CHECK(RawAudioRing::kPacketCapacity * 3ms >= 5 * std::chrono::seconds{RawAudioRing::kSeconds});
}

TEST_CASE("A packet past the last slot of the raw ring is gone, and the next has another source number")
{
	RawAudioRing ring(kSmall);
	Writer writer(ring);
	// Twice, so that the slots are full at other places and the number changes again.
	uint64_t lost = 0;
	std::set<uint64_t> sources;
	for (int round = 0; round < 2; ++round) {
		const uint64_t start = writer.next();
		writer.push(100);
		for (size_t i = 1; i < RawAudioRing::kPacketCapacity; ++i) {
			writer.push(0);
		}
		CHECK(ring.losses().packets == lost);
		// These would have fit by their samples.
		writer.push(100);
		writer.push(0);
		writer.push(3);
		lost += 3;
		CHECK(ring.losses().packets == lost);
		CHECK(ring.losses().samples == 0);

		const uint64_t source = takeWhole(ring).source;
		CHECK(sources.insert(source).second);
		writer.push(100);
		CHECK(ring.losses().packets == lost);

		for (size_t i = 1; i < RawAudioRing::kPacketCapacity; ++i) {
			const RawAudioPacket *packet = ring.front();
			REQUIRE(packet != nullptr);
			REQUIRE(packet->captured.rawTime == start + i);
			REQUIRE(packet->captured.source == source);
			ring.pop();
		}
		const CapturedAudio next = takeWhole(ring);
		CHECK(next.rawTime == start + RawAudioRing::kPacketCapacity + 3);
		CHECK(sources.insert(next.source).second);
		CHECK(ring.front() == nullptr);
		ring.startSource();
	}
}

TEST_CASE("Another source gets another number, and the packets of the last keep theirs")
{
	RawAudioRing ring(kSmall);
	Writer writer(ring);
	ring.startSource();
	writer.push(10);
	writer.push(10);
	ring.startSource();
	writer.push(10);
	writer.push(10);

	const uint64_t first = takeWhole(ring).source;
	CHECK(takeWhole(ring).source == first);
	const uint64_t second = takeWhole(ring).source;
	CHECK(second != first);
	CHECK(takeWhole(ring).source == second);
}

TEST_CASE("The raw ring keeps the header of a packet whose samples cannot be there")
{
	RawAudioRing ring(kSmall);
	Writer writer(ring);
	const std::vector<float> samples(8, 1.0F);
	const auto *plane = reinterpret_cast<const uint8_t *>(samples.data());

	// A sum with the frames already in would wrap for the largest.
	writer.push(1);
	// More frames than the planes have behind them, so that reading any is out of bounds.
	const uint32_t frames = GENERATE(200U, 201U, 0x4000'0000U, 0x8000'0000U, kUint32Max);
	writer.pushPlanes(frames, std::array{plane, plane});
	writer.pushPlanes(8, std::array<const uint8_t *, 2>{plane, nullptr});
	writer.pushPlanes(8, std::array<const uint8_t *, 2>{nullptr, plane});
	writer.pushPlanes(8, std::array{plane});
	writer.pushPlanes(8, {});
	CHECK(ring.losses().samples == 5);
	CHECK(ring.losses().packets == 0);
	writer.push(199);

	takeWhole(ring);
	CHECK(takeWithoutSamples(ring).frames == frames);
	for (int i = 0; i < 4; ++i) {
		CHECK(takeWithoutSamples(ring).frames == 8);
	}
	takeWhole(ring);
	CHECK(ring.front() == nullptr);
}

TEST_CASE("A packet without frames goes through the raw ring and loses nothing")
{
	RawAudioRing ring(kSmall);
	Writer writer(ring);
	writer.push(200);
	// The ring is full, and there are no planes to look at.
	writer.pushPlanes(0, {});
	writer.pushPlanes(0, std::array<const uint8_t *, 2>{nullptr, nullptr});
	CHECK(ring.losses().samples == 0);

	takeWhole(ring);
	for (int i = 0; i < 2; ++i) {
		const CapturedAudio packet = takeWhole(ring);
		CHECK(packet.frames == 0);
		CHECK(packet.rawTime == static_cast<uint64_t>(i) + 1);
	}
	CHECK(ring.front() == nullptr);
}

TEST_CASE("The raw ring takes planes at any address and leaves out those past its channels")
{
	RawAudioRing ring(AudioFormat{100, 1, 1});
	const std::array<float, 2> samples{0.75F, -0.75F};
	std::array<uint8_t, sizeof(samples) + 1> bytes{};
	std::ranges::copy(std::as_bytes(std::span(samples)), std::as_writable_bytes(std::span(bytes)).begin() + 1);
	Writer writer(ring);
	writer.pushPlanes(2, std::array<const uint8_t *, 2>{bytes.data() + 1, nullptr});

	REQUIRE(ring.front() != nullptr);
	CHECK_FALSE(ring.front()->samplesLost);
	std::array<float, 2> copied{};
	CHECK(ring.copySamples(0, 0, copied) == 2);
	CHECK(copied == samples);
}

TEST_CASE("Samples can be copied from any frame of a packet of the raw ring")
{
	RawAudioRing ring(kSmall);
	Writer writer(ring);
	// The packet starts at frame 190 and wraps after 10 of its 50.
	writer.push(190);
	ring.pop();
	writer.push(50);
	writer.push(5);

	const uint32_t from = GENERATE(0U, 9U, 10U, 11U, 49U);
	std::vector<float> samples(60, -1.0F);
	const size_t rest = 50 - from;
	REQUIRE(ring.copySamples(1, from, samples) == rest);
	for (size_t i = 0; i < samples.size(); ++i) {
		REQUIRE(samples[i] == (i < rest ? sampleOf(1, from + i, 1) : -1.0F));
	}

	std::array<float, 1> one{-1.0F};
	CHECK(ring.copySamples(0, from, one) == 1);
	CHECK(one[0] == sampleOf(1, from, 0));

	CHECK(ring.copySamples(0, from, {}) == 0);
	CHECK(ring.copySamples(0, 50, one) == 0);
	CHECK(ring.copySamples(0, 51, one) == 0);
	CHECK(ring.copySamples(0, kUint32Max, one) == 0);
	CHECK(ring.copySamples(2, from, one) == 0);
	CHECK(ring.copySamples(kUint32Max, from, one) == 0);
	CHECK(one[0] == sampleOf(1, from, 0));

	ring.pop();
	ring.pop();
	CHECK(ring.copySamples(0, 0, one) == 0);
}

TEST_CASE("The raw ring holds two seconds of its rate")
{
	CHECK(RawAudioRing(AudioFormat{48000, 2, 2}).frameCapacity() == 96'000);
	CHECK(RawAudioRing(AudioFormat{44100, 2, 2}).frameCapacity() == 88'200);
	CHECK(RawAudioRing(AudioFormat{1, 1, 1}).frameCapacity() == 2);
	CHECK(RawAudioRing(AudioFormat{384'000, 1, 1}).frameCapacity() == 768'000);
}

TEST_CASE("The raw ring bounds its memory for any rate")
{
	const uint32_t rate = GENERATE(384'001U, 0x4000'0000U, 0x7fff'ffffU);
	RawAudioRing ring(AudioFormat{rate, 8, 8});
	CHECK(ring.frameCapacity() == RawAudioRing::kMaxFrameCapacity);
	Writer writer(ring);
	writer.push(1024);
	takeWhole(ring);

	CHECK_THROWS_AS(RawAudioRing(AudioFormat{}), std::invalid_argument);
	CHECK_THROWS_AS(RawAudioRing(AudioFormat{0, 2, 2}), std::invalid_argument);
	CHECK_THROWS_AS(RawAudioRing(AudioFormat{kUint32Max, 2, 2}), std::invalid_argument);
	CHECK_THROWS_AS(RawAudioRing(AudioFormat{48000, kUint32Max, 2}), std::invalid_argument);
	CHECK_THROWS_AS(RawAudioRing(AudioFormat{48000, 0, 0}), std::invalid_argument);
}

TEST_CASE("The raw ring of a match takes a few megabytes at most")
{
	if (!tapeloop::test::kAllocationFailures) {
		SKIP("the bytes on the heap cannot be told here");
	}
	// The samples and 72 bytes for each packet.
	const auto [format, samples] =
		GENERATE(std::pair{AudioFormat{48000, 2, 2}, 768'000}, std::pair{AudioFormat{48000, 8, 8}, 3'072'000});
	const tapeloop::test::LiveBytes live;
	const RawAudioRing ring(format);
	CHECK(live.bytes() >= samples);
	CHECK(live.bytes() <= (samples + 72 * int64_t{RawAudioRing::kPacketCapacity}) * 21 / 20);
}

TEST_CASE("Nothing is allocated for the packets of the raw ring")
{
	RawAudioRing ring(kSmall);
	const std::vector<float> samples(120, 0.5F);
	const auto *plane = reinterpret_cast<const uint8_t *>(samples.data());
	const std::array planes{plane, plane};
	std::array<float, 120> copied{};
	CapturedAudio packet;
	packet.frames = 120;

	const tapeloop::test::AllocationCounter counter;
	// The second of each pair finds no room, and the last round no slot either.
	for (int i = 0; i < 1000; ++i) {
		ring.push(packet, planes);
		ring.push(packet, planes);
		ring.front();
		ring.copySamples(1, 0, copied);
		ring.pop();
		ring.pop();
	}
	for (size_t i = 0; i < RawAudioRing::kPacketCapacity + 10; ++i) {
		ring.push(packet, planes);
	}
	ring.startSource();
	const tapeloop::RawAudioLosses losses = ring.losses();
	CHECK(counter.count() == 0);
	CHECK(losses.samples == 1000 + RawAudioRing::kPacketCapacity - 1);
	CHECK(losses.packets == 10);
	CHECK(copied[119] == 0.5F);
}

TEST_CASE("Pushing to the raw ring and reading from it cannot throw")
{
	STATIC_REQUIRE(noexcept(std::declval<RawAudioRing &>().push(std::declval<const CapturedAudio &>(),
								    std::span<const uint8_t *const>{})));
	STATIC_REQUIRE(noexcept(std::declval<RawAudioRing &>().startSource()));
	STATIC_REQUIRE(noexcept(std::declval<const RawAudioRing &>().front()));
	STATIC_REQUIRE(noexcept(std::declval<const RawAudioRing &>().copySamples(0, 0, std::span<float>{})));
	STATIC_REQUIRE(noexcept(std::declval<RawAudioRing &>().pop()));
	STATIC_REQUIRE(noexcept(std::declval<const RawAudioRing &>().losses()));
}

TEST_CASE("The raw ring keeps and loses what a plain queue would")
{
	struct Expected {
		uint64_t rawTime;
		uint32_t frames;
		uint64_t source;
		bool samplesLost;
	};

	const uint32_t seed = GENERATE(1U, 2U, 3U, 4U);
	CAPTURE(seed);
	std::mt19937 random(seed);
	RawAudioRing ring(seed % 2 == 0 ? kSmall : AudioFormat{100, 8, 8});
	Writer writer(ring);

	std::deque<Expected> queue;
	size_t held = 0;
	uint64_t source = 0;
	tapeloop::RawAudioLosses losses;
	for (int step = 0; step < 60'000; ++step) {
		// Long stretches where more comes in than goes out, and the other way around, so
		// that the ring runs out of samples, out of slots and empty.
		const bool filling = (step / 10'000) % 2 == 0;
		if (below(10, random) < (filling ? 9U : 4U)) {
			const uint32_t kind = below(100, random);
			const uint32_t frames = kind < 50 ? 0 : (kind < 98 ? below(40, random) : below(260, random));
			const uint64_t rawTime = writer.next();
			writer.push(frames);
			if (queue.size() == RawAudioRing::kPacketCapacity) {
				++losses.packets;
				++source;
				continue;
			}
			const bool lost = held + frames > ring.frameCapacity();
			losses.samples += lost ? 1 : 0;
			held += lost ? 0 : frames;
			queue.push_back({rawTime, frames, source, lost});
		} else if (below(1000, random) == 0) {
			ring.startSource();
			++source;
		} else if (queue.empty()) {
			REQUIRE(ring.front() == nullptr);
			ring.pop();
		} else {
			const Expected &expected = queue.front();
			const RawAudioPacket *packet = ring.front();
			REQUIRE(packet != nullptr);
			REQUIRE(packet->captured.rawTime == expected.rawTime);
			REQUIRE(packet->captured.frames == expected.frames);
			REQUIRE(packet->captured.source == expected.source);
			REQUIRE(packet->samplesLost == expected.samplesLost);
			if (!expected.samplesLost) {
				REQUIRE(hasItsSamples(ring, packet->captured));
				held -= expected.frames;
			}
			ring.pop();
			queue.pop_front();
		}
	}
	CHECK(ring.losses().samples == losses.samples);
	CHECK(ring.losses().packets == losses.packets);
	CHECK(losses.samples > 0);
	CHECK(losses.packets > 0);
}

TEST_CASE("One thread writes to the raw ring while another reads, over changes of source")
{
	constexpr uint32_t kSources = 4;
	constexpr uint64_t kPackets = 60'000;
	// Every so many packets the reader stands still until a packet is gone.
	constexpr uint64_t kPause = 20'000;

	RawAudioRing ring(kSmall);
	std::atomic<bool> done{false};

	struct Read {
		uint64_t packets = 0;
		uint64_t withoutSamples = 0;
		uint64_t wrong = 0;
		uint64_t gaps = 0;
		uint64_t lossesUnseen = 0;
	} read;
	std::thread reader([&] {
		std::array<float, 40> samples{};
		std::optional<CapturedAudio> last;
		uint64_t missing = 0;
		uint64_t nextPause = kPause;
		while (true) {
			// Before looking, so that what was written until then is found.
			const bool lastRound = done.load();
			const RawAudioPacket *packet = ring.front();
			if (packet == nullptr) {
				if (lastRound) {
					break;
				}
				std::this_thread::yield();
				continue;
			}
			const CapturedAudio captured = packet->captured;
			const uint64_t expected = last ? last->rawTime + 1 : 0;
			if (captured.rawTime < expected || (last && captured.source < last->source)) {
				++read.wrong;
			} else if (captured.rawTime != expected) {
				// Packets are only missing where the number of the source changes.
				++read.gaps;
				missing += captured.rawTime - expected;
				if (last && captured.source == last->source) {
					++read.wrong;
				}
			}
			if (captured.rawTime >= nextPause) {
				nextPause += kPause;
				const uint64_t gone = ring.losses().packets;
				while (ring.losses().packets == gone && !done.load()) {
					std::this_thread::yield();
				}
			}
			// Every loss before this packet is counted by now.
			const tapeloop::RawAudioLosses losses = ring.losses();
			if (losses.samples < read.withoutSamples || losses.packets < missing) {
				++read.lossesUnseen;
			}
			if (packet->samplesLost) {
				++read.withoutSamples;
			} else {
				for (uint32_t channel = 0; channel < kSmall.channels; ++channel) {
					if (ring.copySamples(channel, 0, samples) != captured.frames) {
						++read.wrong;
					}
					for (uint32_t frame = 0; frame < captured.frames; ++frame) {
						if (samples[frame] != sampleOf(captured.rawTime, frame, channel)) {
							++read.wrong;
						}
					}
				}
			}
			ring.pop();
			++read.packets;
			last = captured;
		}
	});

	// Each source on a thread of its own, the next one once the last is over, as the
	// callback moves from one to another.
	uint64_t next = 0;
	for (uint32_t source = 0; source < kSources; ++source) {
		ring.startSource();
		std::thread([&] {
			std::mt19937 random(source);
			std::array<std::array<float, 40>, 2> planes{};
			for (uint64_t i = 0; i < kPackets; ++i) {
				CapturedAudio packet;
				packet.frames = below(41, random);
				// Lost even with the ring empty, so that the reader is there at once.
				if (below(16, random) == 0) {
					packet.frames = kUint32Max;
				}
				packet.rawTime = next++;
				for (size_t channel = 0; channel < planes.size(); ++channel) {
					for (size_t frame = 0; frame < planes[channel].size(); ++frame) {
						planes[channel][frame] = sampleOf(packet.rawTime, frame, channel);
					}
				}
				ring.push(packet, std::array{reinterpret_cast<const uint8_t *>(planes[0].data()),
							     reinterpret_cast<const uint8_t *>(planes[1].data())});
				if (below(64, random) == 0) {
					std::this_thread::yield();
				}
			}
		}).join();
	}
	done = true;
	reader.join();

	CHECK(read.wrong == 0);
	CHECK(read.lossesUnseen == 0);
	const tapeloop::RawAudioLosses losses = ring.losses();
	CHECK(read.withoutSamples == losses.samples);
	CHECK(read.packets + losses.packets == kSources * kPackets);
	CHECK(read.packets > read.withoutSamples);
	CHECK(losses.samples > 0);
	CHECK(read.gaps > 0);
}
