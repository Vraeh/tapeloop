// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "AacAudio.hpp"

#include "core/AudioFiller.hpp"
#include "core/AudioRing.hpp"
#include "core/AudioSlice.hpp"
#include "core/AudioTimeline.hpp"
#include "core/AudioWindow.hpp"
#include "core/CapturedAudio.hpp"
#include "core/GopSource.hpp"
#include "core/MediaTime.hpp"
#include "decode/AacDecoder.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

using namespace std::chrono_literals;
using tapeloop::AudioFill;
using tapeloop::AudioFiller;
using tapeloop::AudioFormat;
using tapeloop::AudioRead;
using tapeloop::AudioRing;
using tapeloop::AudioTick;
using tapeloop::AudioWindow;
using tapeloop::FrameLocation;
using tapeloop::FrameRange;
using tapeloop::GopRead;
using tapeloop::GopSource;
using tapeloop::kNanosecondTimebase;
using tapeloop::Nanoseconds;
using tapeloop::rescale;
using tapeloop::decode::AacDecoder;
using tapeloop::test::DecodedPart;
using tapeloop::test::DecodedSamples;
using tapeloop::test::decodeSlice;
using tapeloop::test::encodeRun;
using tapeloop::test::kStart;
using tapeloop::test::Planes;
using tapeloop::test::program;
using tapeloop::test::pushRun;
using tapeloop::test::sliceOf;
using tapeloop::test::softTones;

namespace {

// Neither starts nor ends with a packet.
constexpr Nanoseconds kClipStart = kStart + 137ms;
constexpr Nanoseconds kClipLasts = 2'345ms;

class RingSource final : public GopSource {
public:
	explicit RingSource(const AudioRing &ring) : ring_(ring) {}

	size_t gopCount() const noexcept override { return 0; }
	size_t packetCount(size_t) const noexcept override { return 0; }
	FrameLocation locate(Nanoseconds) const noexcept override { return {}; }
	std::vector<Nanoseconds> frameTimes() const override { return {}; }
	GopRead read(size_t) noexcept override { return {}; }

	AudioRead readAudio(Nanoseconds from, Nanoseconds to) noexcept override
	{
		return tapeloop::readAudio(ring_.clip(from, to), from, to);
	}

private:
	const AudioRing &ring_;
};

// The frames of the clip that one decoder gives when it goes through all of the audio.
Planes decodedAtOnce(const AudioRing &ring, uint32_t sampleRate)
{
	const auto frameAt = [sampleRate](Nanoseconds time) {
		return rescale(time.count(), kNanosecondTimebase, {1, static_cast<int32_t>(sampleRate)});
	};
	const DecodedSamples whole = decodeSlice(sliceOf(ring));
	const DecodedPart &front = whole.parts.front();
	Planes planes;
	for (const std::vector<float> &plane : whole.planes) {
		const auto clip = std::span(plane).subspan(static_cast<size_t>(frameAt(kClipStart - front.time)),
							   static_cast<size_t>(frameAt(kClipLasts)));
		planes.emplace_back(clip.begin(), clip.end());
	}
	return planes;
}

// What the window has for each frame as the playhead goes from one place of the clip to another.
// Backwards, the places and the frames are counted from its end.
Planes decodedByPiece(const AudioRing &ring, uint32_t sampleRate, std::span<const Nanoseconds> places,
		      bool backwards = false)
{
	RingSource source(ring);
	AacDecoder decoder;
	AudioWindow window;
	AudioWindow turned;
	AudioFiller filler(window, turned, source, decoder, 1);
	AudioTick tick;
	tick.interval = 20ms;
	tick.withAudio = true;
	tick.playing = true;
	tick.shown = 1;
	tick.clipStart = kClipStart;
	tick.clipEnd = kClipStart + kClipLasts;

	Planes planes;
	tick.reversed = backwards;
	for (const Nanoseconds place : places) {
		tick.position = kClipStart + place;
		static_cast<void>(AudioWindow::Reading(window, tick));
		AudioFill fill;
		for (int works = 0; works < 100 && fill.again == AudioFill::Again::Now; ++works) {
			fill = filler.work();
			CHECK(fill.problem == AudioFill::Problem::None);
		}
		CHECK(fill.again == AudioFill::Again::AfterTick);

		AudioWindow::Reading reading(window, tick);
		REQUIRE(reading.pcm() != nullptr);
		CHECK(reading.format().sampleRate == sampleRate);
		const FrameRange range = reading.covered();
		planes.resize(reading.format().channels);
		std::array<float *, 2> read{};
		REQUIRE(planes.size() == read.size());
		for (size_t i = 0; i < planes.size(); ++i) {
			planes[i].resize(std::max(planes[i].size(), static_cast<size_t>(range.end)));
			read[i] = planes[i].data() + range.begin;
		}
		reading.read(range.begin, static_cast<size_t>(range.end - range.begin), read.data());
	}
	return planes;
}

} // namespace

TEST_CASE("Audio decoded a piece at a time is as if it was decoded at once")
{
	const uint32_t sampleRate = GENERATE(44100u, 48000u);
	const bool backwards = GENERATE(false, true);
	CAPTURE(sampleRate, backwards);
	AudioRing ring;
	pushRun(ring, encodeRun({sampleRate, 2, 2}, softTones(2, sampleRate, 3 * sampleRate)));
	Planes whole = decodedAtOnce(ring, sampleRate);
	if (backwards) {
		for (std::vector<float> &plane : whole) {
			std::ranges::reverse(plane);
		}
	}

	const std::vector<std::vector<Nanoseconds>> orders{{0ms, 500ms, 1'000ms, 1'500ms, 2'345ms},
							   {2'300ms, 1'111ms, 0ms, 1'543ms, 666ms}};
	for (const std::vector<Nanoseconds> &places : orders) {
		CAPTURE(places.front().count());
		const Planes pieces = decodedByPiece(ring, sampleRate, places, backwards);
		// Outside the check, which would print every sample of both.
		const bool same = pieces == whole;
		CHECK(same);
	}
}

// Each piece has other noise where the encoder put noise, so that is only as loud.
TEST_CASE("Noise decoded a piece at a time is as loud as if it was decoded at once")
{
	AudioRing ring;
	pushRun(ring, encodeRun({48000, 2, 2}, program(2, 48000, 3 * 48'000)));
	const Planes whole = decodedAtOnce(ring, 48000);
	const Planes pieces = decodedByPiece(ring, 48000, std::vector<Nanoseconds>{0ms, 700ms, 1'400ms, 2'100ms});

	REQUIRE(pieces.size() == whole.size());
	for (size_t i = 0; i < whole.size(); ++i) {
		REQUIRE(pieces[i].size() == whole[i].size());
		// Half of a piece at a time, so that one that is late or silent does not hide among the rest.
		constexpr size_t kPart = 4'800;
		for (size_t first = 0; first + kPart <= whole[i].size(); first += kPart) {
			CAPTURE(i, first);
			double difference = 0.0;
			double atOnce = 0.0;
			double byPiece = 0.0;
			for (size_t j = first; j < first + kPart; ++j) {
				difference += std::pow(pieces[i][j] - whole[i][j], 2.0);
				atOnce += std::pow(whole[i][j], 2.0);
				byPiece += std::pow(pieces[i][j], 2.0);
			}
			CHECK(difference < 0.1 * atOnce);
			CHECK(std::abs(byPiece / atOnce - 1.0) < 0.01);
		}
	}
}
