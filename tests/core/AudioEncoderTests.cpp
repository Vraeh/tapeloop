// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "core/AudioEncoder.hpp"

#include "AllocationCounter.hpp"
#include "FakeAudioEncoder.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <vector>

using tapeloop::AudioCodec;
using tapeloop::AudioEncodeStatus;
using tapeloop::AudioFormat;
using tapeloop::AudioPacketSink;
using tapeloop::AudioRun;
using tapeloop::EncodedAudioPacket;
using tapeloop::Nanoseconds;
using tapeloop::test::AllocationCounter;
using tapeloop::test::CollectedAudio;
using tapeloop::test::encodeSilence;
using tapeloop::test::FakeAudioEncoder;
using tapeloop::test::HeldSamples;

using namespace std::chrono_literals;

namespace {

constexpr AudioFormat kStereo{48000, 2, 2};
constexpr Nanoseconds kStart{5'000'000'000};
constexpr uint32_t kPacket = 1024;

std::optional<HeldSamples> held(const CollectedAudio::Packet &packet)
{
	return FakeAudioEncoder::heldSamples(packet.data);
}

// Everything the encoder gives out for these calls of encode() and one of finish().
std::vector<CollectedAudio::Packet> packetsOf(const std::vector<uint32_t> &calls)
{
	FakeAudioEncoder encoder;
	CollectedAudio audio;
	REQUIRE(encoder.start(kStereo, kStart) == AudioEncodeStatus::Ok);
	for (const uint32_t frames : calls) {
		REQUIRE(encodeSilence(encoder, frames, audio) == AudioEncodeStatus::Ok);
	}
	REQUIRE(encoder.finish(audio) == AudioEncodeStatus::Ok);
	return audio.packets;
}

// Checks the times of a run without keeping its packets. Its sums stay far from the limits
// of int64_t, so they need none of the arithmetic they check.
class TimeCheck final : public AudioPacketSink {
public:
	TimeCheck(Nanoseconds start, int64_t sampleRate) : start_(start), sampleRate_(sampleRate) {}

	void take(const EncodedAudioPacket &packet) noexcept override
	{
		const std::optional<HeldSamples> samples = FakeAudioEncoder::heldSamples(packet.data);
		const Nanoseconds time = start_ + Nanoseconds{next * 1'000'000'000 / sampleRate_};
		if (!samples || samples->first != next || packet.time != time) {
			++wrong;
		}
		last = packet.time;
		next += packet.samples;
	}

	int64_t next = -int64_t{kPacket};
	int64_t wrong = 0;
	Nanoseconds last{0};

private:
	Nanoseconds start_;
	int64_t sampleRate_;
};

} // namespace

TEST_CASE("An encoder starts a run with its configuration")
{
	FakeAudioEncoder encoder;
	CHECK(encoder.run() == nullptr);

	REQUIRE(encoder.start(kStereo, kStart) == AudioEncodeStatus::Ok);
	const std::shared_ptr<const AudioRun> run = encoder.run();
	REQUIRE(run != nullptr);
	CHECK(run->codec == AudioCodec::AacLc);
	CHECK(run->format == kStereo);
	CHECK(run->config == FakeAudioEncoder::configFor(kStereo));
	CHECK(run->start == kStart);
}

TEST_CASE("The priming of a run comes before its start")
{
	const std::vector<CollectedAudio::Packet> packets = packetsOf({3 * kPacket});

	REQUIRE(packets.size() == 4);
	CHECK(packets[0].preroll);
	CHECK(packets[0].time == kStart - 21'333'333ns);
	CHECK(packets[0].samples == kPacket);
	CHECK(held(packets[0]) == HeldSamples{-1024, 1024, kStart});

	CHECK_FALSE(packets[1].preroll);
	CHECK(packets[1].time == kStart);
	CHECK(held(packets[1]) == HeldSamples{0, 1024, kStart});
	CHECK_FALSE(packets[2].preroll);
	CHECK(packets[2].time == kStart + 21'333'333ns);
	CHECK(held(packets[2]) == HeldSamples{1024, 1024, kStart});
	CHECK_FALSE(packets[3].preroll);
	CHECK(packets[3].time == kStart + 42'666'666ns);
	CHECK(held(packets[3]) == HeldSamples{2048, 1024, kStart});
}

TEST_CASE("An hour of audio keeps its times to the sample")
{
	const uint32_t sampleRate = GENERATE(44100u, 48000u);
	FakeAudioEncoder encoder;
	encoder.packetSize = 0;
	TimeCheck check(kStart, sampleRate);
	const std::vector<float> samples(sampleRate / 100);
	const std::array<const float *, 2> planes{samples.data(), samples.data()};
	REQUIRE(encoder.start({sampleRate, 2, 2}, kStart) == AudioEncodeStatus::Ok);

	int64_t failed = 0;
	size_t allocations = 0;
	{
		const AllocationCounter counter;
		for (int i = 0; i < 100 * 60 * 60; ++i) {
			if (encoder.encode(planes, sampleRate / 100, check) != AudioEncodeStatus::Ok) {
				++failed;
			}
		}
		allocations = counter.count();
	}
	CHECK(failed == 0);
	CHECK(allocations == 0);
	REQUIRE(encoder.finish(check) == AudioEncodeStatus::Ok);

	CHECK(check.wrong == 0);
	CHECK(check.next == int64_t{sampleRate} * 60 * 60);
	CHECK(check.last < kStart + 1h);
	CHECK(check.last >= kStart + 1h - 24ms);
}

TEST_CASE("The packets do not depend on how the audio is cut up")
{
	const std::vector<CollectedAudio::Packet> whole = packetsOf({10'000});
	REQUIRE(whole.size() == 11);

	CHECK(packetsOf({1, 479, 0, 1024, 1025, 3, 5000, 1023, 1445}) == whole);
	CHECK(packetsOf(std::vector<uint32_t>(625, 16)) == whole);
	CHECK(packetsOf({9999, 1}) == whole);
}

TEST_CASE("Finishing a run gives out what the encoder held back")
{
	struct Case {
		uint32_t frames;
		size_t before;
		size_t after;
		int64_t last;
	};
	const Case expected = GENERATE(Case{0, 0, 0, 0}, Case{1, 0, 2, 1}, Case{1023, 0, 2, 1023},
				       Case{1024, 0, 2, 1024}, Case{1025, 0, 3, 1}, Case{2047, 0, 3, 1023},
				       Case{2048, 1, 3, 1024}, Case{2049, 1, 4, 1}, Case{5000, 3, 6, 904});
	CAPTURE(expected.frames);
	FakeAudioEncoder encoder;
	CollectedAudio audio;
	REQUIRE(encoder.start(kStereo, kStart) == AudioEncodeStatus::Ok);
	REQUIRE(encodeSilence(encoder, expected.frames, audio) == AudioEncodeStatus::Ok);
	CHECK(audio.packets.size() == expected.before);
	CHECK(encoder.run() != nullptr);

	REQUIRE(encoder.finish(audio) == AudioEncodeStatus::Ok);
	CHECK(encoder.run() == nullptr);
	REQUIRE(audio.packets.size() == expected.after);
	int64_t next = -1024;
	for (const CollectedAudio::Packet &packet : audio.packets) {
		CHECK(held(packet) == HeldSamples{next, packet.samples, kStart});
		CHECK(packet.preroll == (next < 0));
		next += packet.samples;
	}
	if (!audio.packets.empty()) {
		CHECK(next == expected.frames);
		CHECK(audio.packets.back().samples == expected.last);
	}
}

TEST_CASE("A second run starts afresh")
{
	constexpr AudioFormat kMono{44100, 1, 1};
	FakeAudioEncoder encoder;
	CollectedAudio audio;
	REQUIRE(encoder.start(kStereo, kStart) == AudioEncodeStatus::Ok);
	const std::shared_ptr<const AudioRun> first = encoder.run();
	REQUIRE(encodeSilence(encoder, 1500, audio) == AudioEncodeStatus::Ok);

	// With what the first held back, and without it.
	const bool finished = GENERATE(true, false);
	if (finished) {
		REQUIRE(encoder.finish(audio) == AudioEncodeStatus::Ok);
	}
	CHECK(audio.packets.size() == (finished ? size_t{3} : size_t{0}));
	audio.packets.clear();

	// It can start before the end of the first.
	const Nanoseconds start = kStart + 10ms;
	REQUIRE(encoder.start(kMono, start) == AudioEncodeStatus::Ok);
	REQUIRE(encodeSilence(encoder, 1100, audio) == AudioEncodeStatus::Ok);
	const std::shared_ptr<const AudioRun> second = encoder.run();
	REQUIRE(encoder.finish(audio) == AudioEncodeStatus::Ok);

	REQUIRE(second != nullptr);
	CHECK(second->format == kMono);
	CHECK(second->config != first->config);
	CHECK(second->start == start);
	CHECK(first->format == kStereo);
	CHECK(first->start == kStart);

	REQUIRE(audio.packets.size() == 3);
	CHECK(audio.packets[0].preroll);
	CHECK(audio.packets[0].time == start - 23'219'954ns);
	CHECK(held(audio.packets[0]) == HeldSamples{-1024, 1024, start});
	CHECK(audio.packets[1].time == start);
	CHECK(held(audio.packets[1]) == HeldSamples{0, 1024, start});
	CHECK(audio.packets[2].time == start + 23'219'954ns);
	CHECK(held(audio.packets[2]) == HeldSamples{1024, 76, start});
}

TEST_CASE("A failed call to an encoder ends the run")
{
	FakeAudioEncoder encoder;
	CollectedAudio audio;
	CHECK(encodeSilence(encoder, 1024, audio) == AudioEncodeStatus::Failed);
	CHECK(encoder.finish(audio) == AudioEncodeStatus::Failed);

	REQUIRE(encoder.start(kStereo, kStart) == AudioEncodeStatus::Ok);
	CHECK(encoder.start({48000, 3, 2}, kStart) == AudioEncodeStatus::Unsupported);
	CHECK(encoder.run() == nullptr);

	REQUIRE(encoder.start(kStereo, kStart) == AudioEncodeStatus::Ok);
	const std::vector<float> samples(5000);
	const std::array<const float *, 1> planes{samples.data()};
	CHECK(encoder.encode(planes, 5000, audio) == AudioEncodeStatus::Failed);
	CHECK(encoder.run() == nullptr);
	CHECK(encoder.finish(audio) == AudioEncodeStatus::Failed);
	CHECK(audio.packets.empty());
}

TEST_CASE("The bytes of a fake audio packet tell a damaged one")
{
	std::vector<uint8_t> data = packetsOf({kPacket})[1].data;
	REQUIRE(data.size() == 512);
	REQUIRE(FakeAudioEncoder::heldSamples(data) == HeldSamples{0, 1024, kStart});

	CHECK_FALSE(FakeAudioEncoder::heldSamples({}).has_value());
	data.back() ^= 1;
	CHECK_FALSE(FakeAudioEncoder::heldSamples(data).has_value());
}
