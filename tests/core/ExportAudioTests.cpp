// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "core/AacConfig.hpp"
#include "core/AudioRing.hpp"
#include "core/AudioSlice.hpp"
#include "core/ExportAudio.hpp"

#include "FakeAudioEncoder.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/generators/catch_generators_range.hpp>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <optional>
#include <span>
#include <vector>

using namespace std::chrono_literals;
using tapeloop::AudioBlock;
using tapeloop::AudioEncodeStatus;
using tapeloop::AudioFormat;
using tapeloop::AudioRing;
using tapeloop::AudioSlice;
using tapeloop::ExportAudio;
using tapeloop::kNanosecondTimebase;
using tapeloop::Nanoseconds;
using tapeloop::rescale;
using tapeloop::silentAacPacket;
using tapeloop::sliceAudio;
using tapeloop::test::encodeSilence;
using tapeloop::test::FakeAudioEncoder;
using tapeloop::test::HeldSamples;
using tapeloop::test::RingSink;

namespace {

constexpr Nanoseconds kFileStart = 100s;
constexpr int64_t kPacket = 1024;

using Blocks = std::vector<std::shared_ptr<const AudioBlock>>;

struct Placed {
	int64_t sample = 0;
	// None is silence.
	std::optional<HeldSamples> held;

	bool operator==(const Placed &) const = default;
};

// Audio in one format on a clock that counts samples from the start of the file.
class Sound {
public:
	explicit Sound(AudioFormat format = {48000, 2, 2}) : format_(format) {}

	Nanoseconds timeOf(double sample) const
	{
		return kFileStart + Nanoseconds(static_cast<int64_t>(sample * 1e9 / format_.sampleRate));
	}

	void addRun(double start, uint32_t samples)
	{
		FakeAudioEncoder encoder;
		RingSink sink(ring_);
		REQUIRE(encoder.start(format_, timeOf(start)) == AudioEncodeStatus::Ok);
		ring_.startRun(encoder.run());
		REQUIRE(encodeSilence(encoder, samples, sink) == AudioEncodeStatus::Ok);
		REQUIRE(encoder.finish(sink) == AudioEncodeStatus::Ok);
		REQUIRE(sink.refused == 0);
	}

	Blocks blocks() const { return ring_.clip(Nanoseconds::min(), Nanoseconds::max()); }

	// How far a packet was moved from its time.
	int64_t offsetOf(const Placed &packet) const
	{
		const int64_t start = rescale((packet.held->runStart - kFileStart).count(), kNanosecondTimebase,
					      {1, static_cast<int32_t>(format_.sampleRate)});
		return packet.sample - (start + packet.held->first);
	}

	void take(std::vector<Placed> &placed, std::span<const ExportAudio::Packet> packets) const
	{
		const std::vector<uint8_t> silent = silentAacPacket(format_);
		for (const ExportAudio::Packet &packet : packets) {
			Placed &taken = placed.emplace_back(Placed{packet.sample, std::nullopt});
			if (!std::ranges::equal(packet.data, silent)) {
				taken.held = FakeAudioEncoder::heldSamples(packet.data);
				REQUIRE(taken.held);
			}
		}
	}

	// The track of a file with these GOPs, given where each ends. The audio of one of them
	// can be missing, and the first picture can be before the start.
	std::vector<Placed> track(const std::vector<double> &ends, std::optional<size_t> missing = {},
				  double firstPicture = 0) const
	{
		const Blocks held = blocks();
		ExportAudio audio(format_, timeOf(firstPicture), kFileStart,
				  sliceAudio(held, timeOf(firstPicture), kFileStart));
		std::vector<Placed> placed;
		Nanoseconds from = kFileStart;
		for (size_t gop = 0; gop < ends.size(); ++gop) {
			const Nanoseconds to = timeOf(ends[gop]);
			take(placed, audio.add(gop == missing ? AudioSlice() : sliceAudio(held, from, to), to));
			from = to;
		}
		take(placed, audio.finish(from));

		REQUIRE_FALSE(placed.empty());
		REQUIRE(static_cast<double>(placed.front().sample) > firstPicture - 2 * kPacket - 1);
		REQUIRE(static_cast<double>(placed.front().sample) < firstPicture - kPacket + 1);
		for (size_t i = 1; i < placed.size(); ++i) {
			REQUIRE(placed[i].sample == placed[i - 1].sample + kPacket);
		}
		REQUIRE(static_cast<double>(placed.back().sample + kPacket) >= ends.back());
		return placed;
	}

private:
	AudioFormat format_;
	AudioRing ring_;
};

size_t silentCount(const std::vector<Placed> &track)
{
	return static_cast<size_t>(std::ranges::count_if(track, [](const Placed &p) { return !p.held; }));
}

// Whether a track with packets put before its start is another one from there on.
bool endsWith(const std::vector<Placed> &track, const std::vector<Placed> &other)
{
	return track.size() >= other.size() &&
	       std::equal(other.begin(), other.end(), track.end() - static_cast<std::ptrdiff_t>(other.size()));
}

} // namespace

TEST_CASE("Audio that goes on through a file keeps its time in it")
{
	const uint32_t rate = GENERATE(44100u, 48000u);
	Sound sound({rate, 2, 2});
	// The file starts in the middle of a packet, at the edge of one and a sample around it.
	const double start = GENERATE(-5000.0, -5000.4, -5120.0, -5119.0, -5121.0);
	sound.addRun(start, 60000);

	// Where a GOP ends does not show, be it inside a packet or between two.
	const std::vector<Placed> whole = sound.track({40000});
	const std::vector<Placed> track = sound.track({12000, 12001, 12800, 24000, start + 30 * 1024, 40000});
	REQUIRE(track.size() == whole.size());
	CHECK(silentCount(track) == 0);
	for (size_t i = 0; i < track.size(); ++i) {
		CAPTURE(i);
		REQUIRE(track[i].held);
		CHECK(track[i].held == whole[i].held);
		CHECK(std::abs(sound.offsetOf(track[i])) <= 1);
	}
	CHECK(track.back().sample < 40000);
}

TEST_CASE("Audio that starts in a file comes after silence with its priming")
{
	const double start = GENERATE(0.0, 1.0, 300.0, 1023.0, 1024.0, 7000.0);
	Sound sound;
	sound.addRun(start, 20000);

	const std::vector<Placed> track = sound.track({15000});
	const auto first = std::ranges::find_if(track, [](const Placed &p) { return p.held.has_value(); });
	REQUIRE(first != track.end());
	CHECK(first->held->first == -kPacket);
	CHECK(sound.offsetOf(*first) == 0);
	CHECK(std::all_of(first, track.end(), [](const Placed &p) { return p.held.has_value(); }));

	// A GOP of silence before it has fixed the places of the packets.
	const std::vector<Placed> later = sound.track({start * 0.7, 15000});
	const auto next = std::ranges::find_if(later, [](const Placed &p) { return p.held.has_value(); });
	REQUIRE(next != later.end());
	CHECK(next->held->first <= 0);
	CHECK(std::abs(sound.offsetOf(*next)) <= 513);
}

TEST_CASE("Audio that ends before its file goes on as silence")
{
	Sound sound;
	sound.addRun(-3000, 13000);

	const std::vector<Placed> track = sound.track({6000, 20000, 40000});
	const auto end = std::ranges::find_if(track, [](const Placed &p) { return !p.held; });
	REQUIRE(end != track.begin());
	CHECK((end - 1)->held->first + (end - 1)->held->count == 13000);
	CHECK(std::all_of(end, track.end(), [](const Placed &p) { return !p.held; }));
	CHECK(track.back().sample < 40000);
}

TEST_CASE("Runs in a file keep whole and move half a packet at most")
{
	const double gap = GENERATE(0.0, 1.0, 100.0, 511.0, 511.5, 512.0, 512.5, 513.0, 700.0, 1023.0, 1024.0, 1536.0,
				    1536.5, 5000.0);
	// The last packet of the first run is whole or not.
	const uint32_t samples = GENERATE(20480u, 20481u, 20900u, 21000u, 21503u);
	CAPTURE(gap, samples);
	Sound sound;
	sound.addRun(-1500, samples);
	const double second = -1500.0 + samples + gap;
	sound.addRun(second, 30000);

	const std::vector<Placed> track = sound.track({second - 900, second + 200, second + 9000, second + 20000});
	const HeldSamples *before = nullptr;
	int64_t lastSample = 0;
	int runs = 0;
	for (const Placed &packet : track) {
		if (!packet.held) {
			continue;
		}
		CHECK(std::abs(sound.offsetOf(packet)) <= 513);
		if (before && before->runStart == packet.held->runStart) {
			CHECK(packet.held->first == before->first + kPacket);
			CHECK(packet.sample == lastSample + kPacket);
		} else {
			++runs;
			// Nothing heard is left out but what has no place.
			CHECK((!before || packet.held->first <= 0 || packet.held->first == kPacket));
		}
		before = &*packet.held;
		lastSample = packet.sample;
	}
	CHECK(runs == 2);
	CHECK(silentCount(track) <= static_cast<size_t>(gap / kPacket) + 1);
}

TEST_CASE("Audio missing for a while does not move what is after it")
{
	Sound sound;
	sound.addRun(-1500, 60000);

	const std::vector<Placed> track = sound.track({10000, 20000, 40000}, 1);
	CHECK(silentCount(track) == 7);
	for (const Placed &packet : track) {
		if (packet.held) {
			CHECK(sound.offsetOf(packet) == 0);
		} else {
			// The packets heard at both ends of the hole are not in the missing part.
			CHECK(packet.sample > 10000);
			CHECK(packet.sample < 20000 - kPacket);
		}
	}
}

TEST_CASE("Audio after a hole comes with the packet it is decoded after")
{
	// The run heard after the hole starts in it, and its packets fall anywhere.
	const int start = 12000 + GENERATE(range(0, 1000, 100));
	const int end = 20000 + GENERATE(range(0, 1000, 100));
	Sound sound;
	sound.addRun(-1500, 9000);
	sound.addRun(start, 40000);

	const std::vector<Placed> track = sound.track({10000, static_cast<double>(end), 40000}, 1);
	const auto hole = std::ranges::find_if(track, [](const Placed &p) { return !p.held; });
	const auto after = std::find_if(hole, track.end(), [](const Placed &p) { return p.held.has_value(); });
	REQUIRE(after != track.end());
	CHECK(std::abs(sound.offsetOf(*after)) <= 513);
	CHECK(after->sample - sound.offsetOf(*after) <= end - kPacket);
}

TEST_CASE("A file with nothing to hear is silent from start to end")
{
	const AudioFormat format = GENERATE(AudioFormat{44100, 1, 1}, AudioFormat{48000, 8, 8});
	Sound sound(format);
	const std::vector<Placed> track = sound.track({500, 9000, 9001, 48000});
	CHECK(silentCount(track) == track.size());
	CHECK(track.front().sample == -kPacket);
	CHECK(track.back().sample < 48000);
}

TEST_CASE("The track of a file goes back to its first picture")
{
	const double picture = GENERATE(-0.4, -1.0, -1023.0, -1024.0, -1025.0, -9000.0, -30000.4);
	const std::vector<double> ends = {5000, 15000};
	CAPTURE(picture);
	Sound sound;

	SECTION("with the sound there is")
	{
		sound.addRun(-40000.3, 70000);
		const std::vector<Placed> track = sound.track(ends, {}, picture);
		CHECK(silentCount(track) == 0);
		for (const Placed &packet : track) {
			CHECK(std::abs(sound.offsetOf(packet)) <= 1);
		}
		CHECK(endsWith(track, sound.track(ends)));
	}
	SECTION("in silence before the sound starts")
	{
		sound.addRun(-1500, 40000);
		const std::vector<Placed> track = sound.track(ends, {}, picture);
		const auto first = std::ranges::find_if(track, [](const Placed &p) { return p.held.has_value(); });
		REQUIRE(first != track.end());
		CHECK((first == track.begin() || first->held->first == -kPacket));
		for (const Placed &packet : std::span(first, track.end())) {
			REQUIRE(packet.held);
			CHECK(sound.offsetOf(packet) == 0);
		}
		CHECK(endsWith(track, sound.track(ends)));
	}
	SECTION("in silence if the file has none yet")
	{
		sound.addRun(7000, 40000);
		const std::vector<Placed> track = sound.track(ends, {}, picture);
		const auto first = std::ranges::find_if(track, [](const Placed &p) { return p.held.has_value(); });
		REQUIRE(first != track.end());
		CHECK(first->sample > 5000);
		CHECK(endsWith(track, sound.track(ends)));
	}
}

TEST_CASE("Runs before the start of a file leave the sound after it as it is")
{
	// Where the second run starts from -1000 to 600, a gap of 1112 leaves the last packet of the
	// first 508 samples before the first place of what is heard, just nearer to it than to the one before.
	const double gap = GENERATE(0.0, 300.0, 511.0, 513.0, 1024.0, 1112.0, 5000.0);
	// The second run starts well before the file, just before it, at its start and after it.
	const double second = GENERATE(-9000.0, -1600.0, -1000.0, -300.0, 0.0, 600.0, 4000.0);
	const std::vector<double> ends = {3000, 15000};
	CAPTURE(gap, second);
	Sound sound;
	sound.addRun(second - gap - 20900, 20900);
	sound.addRun(second, 40000);

	const std::vector<Placed> track = sound.track(ends, {}, -15000);
	size_t before = 0;
	for (const Placed &packet : track) {
		if (packet.held) {
			CHECK(std::abs(sound.offsetOf(packet)) <= 513);
			before += packet.sample < -2 * kPacket ? 1 : 0;
		}
	}
	CHECK(before >= 5);
	CHECK(endsWith(track, sound.track(ends)));
}

TEST_CASE("The silence of an endless file is left out")
{
	const AudioFormat format{48000, 2, 2};
	Sound sound(format);
	const double far = 48000.0 * 3600 * 24 * 365;
	sound.addRun(far, 9000);

	ExportAudio audio(format, kFileStart, kFileStart, {});
	const Nanoseconds from = sound.timeOf(far);
	const size_t silent = audio.add({}, from).size();
	CHECK(silent == 28125);
	std::vector<Placed> placed;
	sound.take(placed, audio.add(sliceAudio(sound.blocks(), from, from + 100ms), from + 100ms));
	REQUIRE_FALSE(placed.empty());
	CHECK(silentCount(placed) == 0);
	CHECK(std::abs(sound.offsetOf(placed.front())) <= 513);
	CHECK(audio.finish(Nanoseconds::max()).empty());
}
