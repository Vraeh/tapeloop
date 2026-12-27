// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "core/AudioSlice.hpp"

#include "AllocationCounter.hpp"
#include "FakeAudioEncoder.hpp"
#include "SyntheticEncoder.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <new>
#include <optional>
#include <span>
#include <utility>
#include <vector>

using tapeloop::AudioBlock;
using tapeloop::AudioBlockBuilder;
using tapeloop::AudioCodec;
using tapeloop::AudioEncodeStatus;
using tapeloop::AudioFormat;
using tapeloop::AudioPacketSink;
using tapeloop::AudioRun;
using tapeloop::AudioSlice;
using tapeloop::EncodedAudioPacket;
using tapeloop::Gop;
using tapeloop::GopBuilder;
using tapeloop::Nanoseconds;
using tapeloop::Rational;
using tapeloop::sliceAudio;
using tapeloop::test::AllocationFailure;
using tapeloop::test::encodeSilence;
using tapeloop::test::FakeAudioEncoder;
using tapeloop::test::HeldSamples;
using tapeloop::test::SyntheticEncoder;

using namespace std::chrono_literals;

namespace {

using Blocks = std::vector<std::shared_ptr<const AudioBlock>>;

constexpr AudioFormat kStereo{48000, 2, 2};
constexpr AudioFormat kMono{44100, 1, 1};
constexpr Nanoseconds kStart{5'000'000'000};
constexpr int64_t kPacket = FakeAudioEncoder::kPacketSamples;

// Three packets of 1024 samples at 48 kHz, a whole number of nanoseconds.
constexpr Nanoseconds kThreePackets = 64ms;

// Puts the packets of one run after another in blocks, as an AudioRing does.
class Recorder final : public AudioPacketSink {
public:
	void start(std::shared_ptr<const AudioRun> run)
	{
		seal();
		builder_.setRun(std::move(run));
	}
	void take(const EncodedAudioPacket &packet) noexcept override
	{
		builder_.append(packet);
		if (builder_.full()) {
			seal();
		}
	}
	void seal()
	{
		if (!builder_.empty()) {
			blocks.push_back(builder_.snapshot());
			builder_.clear();
		}
	}

	// A run of the fake encoder, whole: a priming packet, and one for every 1024 frames.
	std::shared_ptr<const AudioRun> record(Nanoseconds time, int64_t frames, const AudioFormat &format = kStereo)
	{
		FakeAudioEncoder encoder;
		REQUIRE(encoder.start(format, time) == AudioEncodeStatus::Ok);
		const std::shared_ptr<const AudioRun> run = encoder.run();
		start(run);
		REQUIRE(encodeSilence(encoder, static_cast<uint32_t>(frames), *this) == AudioEncodeStatus::Ok);
		REQUIRE(encoder.finish(*this) == AudioEncodeStatus::Ok);
		seal();
		return run;
	}

	Blocks blocks;

private:
	AudioBlockBuilder builder_;
};

// A packet of a slice by its run and where it is in it, from the first one that is not
// priming: that of the fake encoder is -1.
struct Place {
	const AudioRun *run = nullptr;
	int64_t packet = 0;
	bool preroll = false;

	bool operator==(const Place &) const = default;
};

std::vector<Place> operator+(std::vector<Place> a, const std::vector<Place> &b)
{
	a.insert(a.end(), b.begin(), b.end());
	return a;
}

std::vector<Place> preroll(const std::shared_ptr<const AudioRun> &run, int64_t first, int64_t last)
{
	std::vector<Place> result;
	for (int64_t packet = first; packet <= last; ++packet) {
		result.push_back({run.get(), packet, true});
	}
	return result;
}

std::vector<Place> heard(const std::shared_ptr<const AudioRun> &run, int64_t first, int64_t last)
{
	std::vector<Place> result = preroll(run, first, last);
	for (Place &place : result) {
		place.preroll = false;
	}
	return result;
}

// Finds each packet of a slice in its blocks, by its data, and checks what the slice says of
// all of them against what the blocks do.
std::vector<Place> placesIn(const AudioSlice &slice, int64_t primingPackets = 1)
{
	std::vector<Place> result;
	size_t bytes = 0;
	std::optional<Nanoseconds> end;
	for (const EncodedAudioPacket &packet : slice.packets) {
		for (const auto &block : slice.blocks) {
			for (size_t i = 0; i < block->packets().size(); ++i) {
				const auto &record = block->packets()[i];
				if (block->packetData(i).data() != packet.data.data()) {
					continue;
				}
				CHECK(packet.data.size() == record.size);
				CHECK(packet.time == record.time);
				CHECK(packet.samples == record.samples);
				if (!packet.preroll) {
					const Nanoseconds packetEnd = endTimeOf(record, block->run().format);
					end = end ? std::max(*end, packetEnd) : packetEnd;
				}
				result.push_back({&block->run(),
						  static_cast<int64_t>(block->firstIndex() + i) - primingPackets,
						  packet.preroll});
			}
		}
		bytes += packet.data.size();
	}
	REQUIRE(result.size() == slice.packets.size());
	CHECK(slice.byteSize == bytes);
	CHECK(slice.endTime == end.value_or(0ns));
	CHECK(slice.empty() == result.empty());
	CHECK(slice.run() == (result.empty() ? nullptr : result.back().run));
	return result;
}

std::vector<Place> placesIn(const Blocks &blocks, Nanoseconds from, Nanoseconds to)
{
	return placesIn(sliceAudio(blocks, from, to));
}

std::shared_ptr<const AudioRun> runAt(Nanoseconds start, const AudioFormat &format = kStereo,
				      std::vector<uint8_t> config = {1, 2})
{
	return std::make_shared<const AudioRun>(AudioRun{AudioCodec::AacLc, format, std::move(config), start});
}

EncodedAudioPacket packetAt(Nanoseconds time, uint32_t samples, bool preroll = false)
{
	static constexpr std::array<uint8_t, 16> kData{};
	return {kData, time, samples, preroll};
}

std::vector<std::shared_ptr<const Gop>> recordGops(SyntheticEncoder &encoder, int64_t gopLength, int64_t count)
{
	std::vector<std::shared_ptr<const Gop>> gops;
	GopBuilder builder(encoder.frameDuration());
	for (int64_t frame = 0; frame < count * gopLength; ++frame) {
		builder.append(encoder.next());
		if ((frame + 1) % gopLength == 0) {
			gops.push_back(builder.seal());
		}
	}
	return gops;
}

} // namespace

TEST_CASE("an audio slice of a GOP has every packet that meets it", "[audio]")
{
	const AudioFormat format = GENERATE(kStereo, kMono);
	const Rational frame = GENERATE(Rational{1, 60}, Rational{1001, 60000});
	const int64_t gopLength = GENERATE(30, 60);
	const int64_t rate = format.sampleRate;

	Recorder recorder;
	const std::shared_ptr<const AudioRun> run = recorder.record(kStart, 12 * rate, format);
	SyntheticEncoder video({frame, gopLength, 64, 16, 0, kStart + 777'777'777ns});
	const auto gops = recordGops(video, gopLength, 10);

	std::optional<int64_t> lastHeard;
	bool lastCrosses = false;
	for (const auto &gop : gops) {
		const AudioSlice slice = sliceAudio(recorder.blocks, *gop);
		REQUIRE(slice.packets.size() >= 2);
		CHECK(slice.run() == run.get());

		// Which samples play in the GOP, without rounding: a sample at n / rate seconds is
		// compared with a time as n * 1e9 and time * rate.
		const int64_t from = (gop->startTime() - run->start).count() * rate;
		const int64_t to = (gop->endTime() - run->start).count() * rate;
		int64_t first = 0;
		while ((first + 1) * kPacket * 1'000'000'000 <= from) {
			++first;
		}
		int64_t last = first;
		while ((last + 1) * kPacket * 1'000'000'000 < to) {
			++last;
		}
		// A packet can end up to 2 ns later than its time and its length say, each of them
		// rounded down. One that only meets the GOP in those can be its pre-roll.
		const bool barely = (first + 1) * kPacket * 1'000'000'000 < from + 2 * rate;
		const std::vector<Place> places = placesIn(slice);
		const std::vector<Place> whole = preroll(run, first - 1, first - 1) + heard(run, first, last);
		CHECK((places == whole ||
		       (barely && places == preroll(run, first, first) + heard(run, first + 1, last))));

		for (const EncodedAudioPacket &packet : slice.packets) {
			const std::optional<HeldSamples> held = FakeAudioEncoder::heldSamples(packet.data);
			REQUIRE(held);
			CHECK(run->timeOf(held->first) == packet.time);
			CHECK(held->count == packet.samples);
		}

		// The next slice goes on from this one, with the packet across the boundary in both.
		const int64_t firstHeard = places[1].packet;
		if (lastHeard) {
			CHECK(firstHeard == (lastCrosses ? *lastHeard : *lastHeard + 1));
		}
		lastHeard = places.back().packet;
		lastCrosses = slice.endTime > gop->endTime();
	}
}

TEST_CASE("an audio slice can start and end between two packets", "[audio]")
{
	Recorder recorder;
	const std::shared_ptr<const AudioRun> run = recorder.record(kStart, 100 * kPacket);
	const Nanoseconds end = kStart + 100ms;
	// Packet 3 starts here, and packet 2 ends 1 ns before, as its time and its length are both
	// rounded down.
	const Nanoseconds boundary = kStart + kThreePackets;
	REQUIRE(recorder.blocks[0]->packets()[4].time == boundary);
	REQUIRE(endTimeOf(recorder.blocks[0]->packets()[3], kStereo) == boundary - 1ns);

	CHECK(placesIn(recorder.blocks, kStart, boundary - 1ns) == preroll(run, -1, -1) + heard(run, 0, 2));
	CHECK(placesIn(recorder.blocks, kStart, boundary) == preroll(run, -1, -1) + heard(run, 0, 2));
	CHECK(placesIn(recorder.blocks, kStart, boundary + 1ns) == preroll(run, -1, -1) + heard(run, 0, 3));

	CHECK(placesIn(recorder.blocks, boundary - 2ns, end) == preroll(run, 1, 1) + heard(run, 2, 4));
	CHECK(placesIn(recorder.blocks, boundary - 1ns, end) == preroll(run, 2, 2) + heard(run, 3, 4));
	CHECK(placesIn(recorder.blocks, boundary, end) == preroll(run, 2, 2) + heard(run, 3, 4));
	CHECK(placesIn(recorder.blocks, boundary + 1ns, end) == preroll(run, 2, 2) + heard(run, 3, 4));
}

TEST_CASE("an audio slice takes its pre-roll from the block before", "[audio]")
{
	Recorder recorder;
	const std::shared_ptr<const AudioRun> run = recorder.record(kStart, 100 * kPacket);
	REQUIRE(recorder.blocks.size() == 5);

	// The second block starts with packet 23, the priming being the first of the first one.
	const Nanoseconds from = recorder.blocks[1]->startTime() + 1ns;
	const Nanoseconds to = recorder.blocks[1]->lastTime();
	const AudioSlice slice = sliceAudio(recorder.blocks, from, to);
	CHECK(placesIn(slice) == preroll(run, 22, 22) + heard(run, 23, 45));
	CHECK(slice.blocks == Blocks{recorder.blocks[0], recorder.blocks[1]});

	// Without that block the first one cannot be decoded right.
	const auto later = std::span(recorder.blocks).subspan(1);
	CHECK(placesIn(sliceAudio(later, from, to)) == preroll(run, 23, 23) + heard(run, 24, 45));
}

TEST_CASE("an audio slice brings the priming of a run that starts in it", "[audio]")
{
	// Three packets of priming, as an encoder with more delay than FFmpeg's gives.
	Recorder recorder;
	const auto recordRun = [&recorder](Nanoseconds start) {
		const std::shared_ptr<const AudioRun> run = runAt(start);
		recorder.start(run);
		for (int64_t i = -3; i < 30; ++i) {
			recorder.take(packetAt(run->timeOf(i * kPacket), kPacket, i < 0));
		}
		recorder.seal();
		return run;
	};
	const auto places = [&recorder](Nanoseconds from, Nanoseconds to) {
		return placesIn(sliceAudio(recorder.blocks, from, to), 3);
	};

	const std::shared_ptr<const AudioRun> first = recordRun(kStart);
	const Nanoseconds to = kStart + 50ms;
	CHECK(places(kStart - 1s, to) == preroll(first, -3, -1) + heard(first, 0, 2));
	CHECK(places(kStart, to) == preroll(first, -3, -1) + heard(first, 0, 2));
	// What is before the span is no more than one packet, priming or not.
	CHECK(places(kStart + 1ns, to) == preroll(first, -1, -1) + heard(first, 0, 2));
	CHECK(places(kStart + 30ms, to) == preroll(first, 0, 0) + heard(first, 1, 2));

	// The second run goes on where the first one ends, at 640 ms, so its priming is timed as
	// the last packets of that one.
	const std::shared_ptr<const AudioRun> second = recordRun(kStart + 640ms);
	const Nanoseconds from = kStart + 610ms;
	CHECK(places(from, kStart + 650ms) ==
	      preroll(first, 27, 27) + heard(first, 28, 29) + preroll(second, -3, -1) + heard(second, 0, 0));
	// Nothing of it is heard yet.
	CHECK(places(from, kStart + 640ms) == preroll(first, 27, 27) + heard(first, 28, 29));

	// Packets before the start that are not flagged are no priming.
	Recorder unflagged;
	const std::shared_ptr<const AudioRun> run = runAt(kStart);
	unflagged.start(run);
	for (int64_t i = -3; i < 3; ++i) {
		unflagged.take(packetAt(run->timeOf(i * kPacket), kPacket));
	}
	unflagged.seal();
	CHECK(placesIn(sliceAudio(unflagged.blocks, kStart - 1s, to), 3) == preroll(run, -1, -1) + heard(run, 0, 2));

	// Nor do they come with the priming when they are before it.
	Recorder mixed;
	mixed.start(run);
	for (int64_t i = -5; i < 3; ++i) {
		mixed.take(packetAt(run->timeOf(i * kPacket), kPacket, i >= -3 && i < 0));
	}
	mixed.seal();
	CHECK(placesIn(sliceAudio(mixed.blocks, kStart - 1s, to), 5) == preroll(run, -3, -1) + heard(run, 0, 2));
}

TEST_CASE("an audio slice hears a packet across the start of its run from there on", "[audio]")
{
	// A packet and a half of priming, so the second one is heard from its middle.
	Recorder recorder;
	const std::shared_ptr<const AudioRun> before = recorder.record(kStart, 20 * kPacket, kMono);
	const std::shared_ptr<const AudioRun> run = runAt(kStart + 400ms);
	recorder.start(run);
	recorder.take(packetAt(run->timeOf(-3 * kPacket / 2), kPacket, true));
	for (int64_t i = 0; i < 10; ++i) {
		recorder.take(packetAt(run->timeOf(i * kPacket - kPacket / 2), kPacket));
	}
	recorder.seal();

	const Nanoseconds end = run->start + 25ms;
	CHECK(placesIn(recorder.blocks, run->start, end) == preroll(run, -1, -1) + heard(run, 0, 1));
	CHECK(placesIn(recorder.blocks, run->start - 1ns, end) == preroll(run, -1, -1) + heard(run, 0, 1));
	CHECK(placesIn(recorder.blocks, run->start + 1ns, end) == preroll(run, -1, -1) + heard(run, 0, 1));

	// Its time is in the first of these spans, but nothing of it is heard there, so the run in
	// another format before it keeps its place.
	const Nanoseconds from = kStart + 380ms;
	CHECK(placesIn(recorder.blocks, from, run->start) == preroll(before, 15, 15) + heard(before, 16, 17));
	CHECK(placesIn(recorder.blocks, from, run->start + 1ns) == preroll(run, -1, -1) + heard(run, 0, 0));
}

TEST_CASE("an audio slice is empty when nothing is heard", "[audio]")
{
	Recorder recorder;
	const std::shared_ptr<const AudioRun> run = recorder.record(kStart, 30 * kPacket);
	const Nanoseconds end = recorder.blocks.back()->endTime();
	recorder.record(end + 1s, 30 * kPacket);

	CHECK(placesIn({}, kStart, end).empty());
	// Priming alone, between two runs, and after the last.
	CHECK(placesIn(recorder.blocks, kStart - 10ms, kStart).empty());
	CHECK(placesIn(recorder.blocks, end, end + 1s).empty());
	CHECK(placesIn(recorder.blocks, end + 5s, end + 6s).empty());
	CHECK(placesIn(recorder.blocks, end - 1ns, end + 1s) == preroll(run, 28, 28) + heard(run, 29, 29));
	// No span.
	CHECK(placesIn(recorder.blocks, kStart + 100ms, kStart + 100ms).empty());
	CHECK(placesIn(recorder.blocks, kStart + 200ms, kStart + 100ms).empty());
}

TEST_CASE("an audio slice does not hear a packet without the one before it", "[audio]")
{
	Recorder recorder;
	const std::shared_ptr<const AudioRun> run = recorder.record(kStart, 100 * kPacket);
	const std::shared_ptr<const AudioRun> other = recorder.record(kStart + 3s, 100 * kPacket, kMono);
	Blocks blocks = recorder.blocks;
	REQUIRE(blocks.size() == 10);

	// The run goes on after a hole of one block. Packet 47 is the first after it.
	blocks.erase(blocks.begin() + 1);
	const Nanoseconds hole = blocks[1]->startTime();
	CHECK(placesIn(blocks, kStart + 480ms, hole + 25ms) ==
	      preroll(run, 21, 21) + heard(run, 22, 22) + preroll(run, 47, 47) + heard(run, 48, 48));
	// Alone it is no audio, and it is not how far the audio reaches.
	CHECK(placesIn(blocks, hole, hole + 10ms).empty());
	CHECK(placesIn(blocks, kStart + 480ms, hole + 10ms) == preroll(run, 21, 21) + heard(run, 22, 22));

	// The block of another run before it does not help, even where its index would follow.
	Recorder twin;
	twin.record(kStart, 23 * kPacket);
	REQUIRE(twin.blocks.size() == 1);
	REQUIRE(twin.blocks[0]->packets().size() == recorder.blocks[1]->firstIndex());
	const Blocks strangers{twin.blocks[0], recorder.blocks[1]};
	const Nanoseconds second = recorder.blocks[1]->startTime();
	CHECK(placesIn(strangers, second, second + 25ms) == preroll(run, 23, 23) + heard(run, 24, 24));

	// Nor does such a packet take the place of a run in another format.
	blocks.erase(blocks.begin() + 4);
	REQUIRE(&blocks[4]->run() == other.get());
	REQUIRE(blocks[4]->firstIndex() == 24);
	const Nanoseconds start = blocks[4]->startTime();
	CHECK(placesIn(blocks, kStart + 2110ms, start + 1ns) == preroll(run, 97, 97) + heard(run, 98, 99));
	CHECK(placesIn(blocks, kStart + 2110ms, start + 25ms) == preroll(other, 23, 23) + heard(other, 24, 24));
}

TEST_CASE("an audio slice copes with gaps and overlaps in a run", "[audio]")
{
	Recorder recorder;
	const std::shared_ptr<const AudioRun> run = runAt(kStart);
	recorder.start(run);
	// The second packet plays past the end of the third, and the fourth comes after a gap.
	recorder.take(packetAt(kStart, 480));
	recorder.take(packetAt(kStart + 10ms, 4800));
	recorder.take(packetAt(kStart + 20ms, 480));
	recorder.take(packetAt(kStart + 200ms, 480));
	recorder.take(packetAt(kStart + 210ms, 480));
	recorder.seal();
	const auto places = [&recorder](Nanoseconds from, Nanoseconds to) {
		return placesIn(sliceAudio(recorder.blocks, from, to), 0);
	};

	CHECK(places(kStart, kStart + 1s) == heard(run, 0, 4));
	CHECK(places(kStart + 50ms, kStart + 100ms) == preroll(run, 0, 0) + heard(run, 1, 1));
	// The third is not heard here, but the fourth needs it.
	CHECK(places(kStart + 50ms, kStart + 205ms) ==
	      preroll(run, 0, 0) + heard(run, 1, 1) + preroll(run, 2, 2) + heard(run, 3, 3));
	CHECK(places(kStart + 150ms, kStart + 205ms) == preroll(run, 2, 2) + heard(run, 3, 3));
	CHECK(places(kStart + 150ms, kStart + 200ms).empty());

	// The second ends last of all the packets heard.
	CHECK(sliceAudio(recorder.blocks, kStart, kStart + 100ms).endTime == kStart + 110ms);
}

TEST_CASE("an audio slice has what is heard on both sides of a block that is not", "[audio]")
{
	Recorder recorder;
	const std::shared_ptr<const AudioRun> run = runAt(kStart);
	recorder.start(run);
	// The second packet still plays when the next run starts, long after those of another block.
	recorder.take(packetAt(kStart, 480));
	recorder.take(packetAt(kStart + 10ms, 4800));
	recorder.seal();
	recorder.take(packetAt(kStart + 20ms, 480));
	recorder.take(packetAt(kStart + 30ms, 480));
	const std::shared_ptr<const AudioRun> next = runAt(kStart + 90ms);
	recorder.start(next);
	recorder.take(packetAt(kStart + 90ms, 480));
	recorder.seal();
	REQUIRE(recorder.blocks.size() == 3);

	const AudioSlice slice = sliceAudio(recorder.blocks, kStart + 60ms, kStart + 200ms);
	CHECK(placesIn(slice, 0) == preroll(run, 0, 0) + heard(run, 1, 1) + heard(next, 0, 0));
	CHECK(slice.blocks.size() == 2);
}

TEST_CASE("an audio slice has one configuration", "[audio]")
{
	const std::shared_ptr<const AudioRun> first = runAt(kStart);
	const auto [other, alike] = GENERATE(std::pair{runAt(kStart + 200ms), true},
					     std::pair{runAt(kStart + 200ms, kStereo, {1, 3}), false},
					     std::pair{runAt(kStart + 200ms, kStereo, {1}), false},
					     std::pair{runAt(kStart + 200ms, {44100, 2, 2}), false},
					     std::pair{runAt(kStart + 200ms, {48000, 4, 5}), false});
	const std::shared_ptr<const AudioRun> last = runAt(kStart + 400ms);

	Recorder recorder;
	for (const auto &run : {first, other, last}) {
		recorder.start(run);
		for (int64_t i = -1; i < 9; ++i) {
			recorder.take(packetAt(run->timeOf(i * kPacket), kPacket, i < 0));
		}
	}
	recorder.seal();

	const std::vector<Place> ofFirst = preroll(first, 6, 6) + heard(first, 7, 8);
	const std::vector<Place> ofOther = preroll(other, -1, -1) + heard(other, 0, 0);
	const Nanoseconds from = kStart + 160ms;
	const AudioSlice slice = sliceAudio(recorder.blocks, from, kStart + 210ms);
	CHECK(placesIn(slice) == (alike ? ofFirst + ofOther : ofOther));
	CHECK(slice.blocks.size() == (alike ? 2 : 1));

	// The last run is like the first, but between them there can be another.
	const std::vector<Place> ofLast = preroll(last, -1, -1) + heard(last, 0, 0);
	const std::vector<Place> places = placesIn(recorder.blocks, from, kStart + 410ms);
	CHECK(places == (alike ? ofFirst + preroll(other, -1, -1) + heard(other, 0, 8) + ofLast : ofLast));
}

TEST_CASE("an audio slice reaches as far whatever comes after it", "[audio]")
{
	Recorder recorder;
	recorder.record(kStart, 100 * kPacket);
	const Nanoseconds from = kStart + 10ms;
	const Nanoseconds to = kStart + 500ms;
	const AudioSlice whole = sliceAudio(recorder.blocks, from, to);

	// Packet 22 is the last of the first block and ends before the span does.
	const auto first = std::span(recorder.blocks).first(1);
	const AudioSlice early = sliceAudio(first, from, to);
	CHECK(early.endTime == first.front()->endTime());
	CHECK(early.endTime < whole.endTime);
	CHECK(whole.endTime > to);

	const AudioSlice covered = sliceAudio(first, from, kStart + 480ms);
	CHECK(covered.endTime == sliceAudio(recorder.blocks, from, kStart + 480ms).endTime);
}

TEST_CASE("an audio slice keeps the blocks it points into", "[audio]")
{
	Recorder recorder;
	recorder.record(kStart, 100 * kPacket);
	Blocks blocks = std::move(recorder.blocks);
	const std::weak_ptr<const AudioBlock> unused = blocks[3];

	AudioSlice copy;
	{
		const AudioSlice slice = sliceAudio(blocks, kStart + 600ms, kStart + 1100ms);
		blocks.clear();
		copy = slice;
	}
	CHECK(unused.expired());
	CHECK(copy.blocks.size() == 2);
	REQUIRE(copy.run() != nullptr);
	CHECK(copy.run()->config == FakeAudioEncoder::configFor(kStereo));
	for (const EncodedAudioPacket &packet : copy.packets) {
		CHECK(FakeAudioEncoder::heldSamples(packet.data));
	}
}

TEST_CASE("an audio slice takes any times", "[audio]")
{
	constexpr Nanoseconds kMin = Nanoseconds::min();
	constexpr Nanoseconds kMax = Nanoseconds::max();
	Recorder recorder;
	const std::shared_ptr<const AudioRun> early = runAt(kMin);
	recorder.start(early);
	recorder.take(packetAt(kMin, kPacket));
	recorder.take(packetAt(kMin + 1ns, 65'535));
	const std::shared_ptr<const AudioRun> late = runAt(kMax - 2ns);
	recorder.start(late);
	recorder.take(packetAt(kMax - 3ns, kPacket, true));
	recorder.take(packetAt(kMax - 2ns, kPacket));
	recorder.take(packetAt(kMax - 1ns, 65'535));
	recorder.seal();

	CHECK(placesIn(recorder.blocks, kMin, kMax) == heard(early, -1, 0) + preroll(late, -1, -1) + heard(late, 0, 1));
	CHECK(placesIn(recorder.blocks, kMax - 1ns, kMax) == preroll(late, -1, -1) + heard(late, 0, 1));
	CHECK(placesIn(recorder.blocks, kMax, kMin).empty());
	CHECK(sliceAudio(recorder.blocks, kMin, kMax).endTime == kMax);
}

TEST_CASE("an audio slice fails only for lack of memory", "[audio]")
{
	if (!tapeloop::test::kAllocationFailures) {
		SKIP("allocations cannot be made to fail in this build");
	}
	Recorder recorder;
	recorder.record(kStart, 100 * kPacket);

	size_t failures = 0;
	for (bool failed = true; failed; failures += failed) {
		CAPTURE(failures);
		AudioSlice slice;
		bool triggered = false;
		{
			const AllocationFailure failure(failures);
			try {
				slice = sliceAudio(recorder.blocks, kStart, kStart + 1s);
				failed = false;
			} catch (const std::bad_alloc &) {
			}
			triggered = failure.triggered();
		}
		CHECK(triggered == failed);
		CHECK(slice.packets.size() == (failed ? 0 : 48));
	}
	CHECK(failures > 0);
	for (const auto &block : recorder.blocks) {
		CHECK(block.use_count() == 1);
	}
}
