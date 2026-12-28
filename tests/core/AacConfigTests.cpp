// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "core/AacConfig.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <vector>

using tapeloop::aacLcConfig;
using tapeloop::AudioFormat;
using tapeloop::silentAacPacket;

namespace {

using Config = std::array<uint8_t, 5>;

} // namespace

TEST_CASE("The AAC configuration of a format is the one FFmpeg's encoder writes")
{
	struct Case {
		AudioFormat format;
		Config config;
	};
	// What FFmpeg 8.1 wrote for each of them.
	const Case expected = GENERATE(Case{{48000, 2, 2}, {0x11, 0x90, 0x56, 0xe5, 0x00}},
				       Case{{44100, 2, 2}, {0x12, 0x10, 0x56, 0xe5, 0x00}},
				       Case{{48000, 1, 1}, {0x11, 0x88, 0x56, 0xe5, 0x00}},
				       Case{{44100, 6, 6}, {0x12, 0x30, 0x56, 0xe5, 0x00}},
				       Case{{48000, 8, 8}, {0x11, 0xb8, 0x56, 0xe5, 0x00}},
				       Case{{96000, 5, 5}, {0x10, 0x28, 0x56, 0xe5, 0x00}},
				       Case{{7350, 3, 3}, {0x16, 0x18, 0x56, 0xe5, 0x00}});
	CAPTURE(expected.format.sampleRate, expected.format.channels);
	CHECK(aacLcConfig(expected.format) == expected.config);
}

TEST_CASE("Every rate and layout of AAC has a configuration of its own")
{
	constexpr std::array<uint32_t, 13> kRates{96000, 88200, 64000, 48000, 44100, 32000, 24000,
						  22050, 16000, 12000, 11025, 8000,  7350};
	constexpr std::array<uint32_t, 7> kLayouts{1, 2, 3, 4, 5, 6, 8};
	for (size_t rate = 0; rate < kRates.size(); ++rate) {
		for (size_t layout = 0; layout < kLayouts.size(); ++layout) {
			CAPTURE(kRates[rate], kLayouts[layout]);
			const std::optional<Config> config =
				aacLcConfig({kRates[rate], kLayouts[layout], kLayouts[layout]});
			REQUIRE(config);
			const uint32_t bits = uint32_t{(*config)[0]} << 8 | (*config)[1];
			CHECK(bits >> 11 == 2);
			CHECK((bits >> 7 & 0xf) == rate);
			CHECK((bits >> 3 & 0xf) == layout + 1);
			CHECK((bits & 0x7) == 0);
		}
	}
}

TEST_CASE("A format that AAC has no number for has no configuration")
{
	const AudioFormat format = GENERATE(AudioFormat{44056, 2, 2}, AudioFormat{0, 2, 2}, AudioFormat{192000, 2, 2},
					    AudioFormat{48000, 0, 0}, AudioFormat{48000, 7, 7},
					    AudioFormat{48000, 9, 9}, AudioFormat{48000, 2, 3},
					    AudioFormat{48000, 6, 2});
	CAPTURE(format.sampleRate, format.channels, format.layout);
	CHECK_FALSE(aacLcConfig(format));
}

TEST_CASE("A silent AAC packet has the elements of its layout and nothing in them")
{
	struct Case {
		uint32_t channels;
		std::vector<uint8_t> packet;
	};
	// Each element is its id in 3 bits, its number among those of its kind in 4, a 1 for the
	// common window of a pair, and zeros. 0b111 ends the packet.
	const Case expected = GENERATE(
		Case{1, {0x00, 0x00, 0x00, 0x07}}, Case{2, {0x21, 0x00, 0x00, 0x00, 0x00, 0x1c}},
		Case{3, {0x00, 0x00, 0x00, 0x01, 0x08, 0x00, 0x00, 0x00, 0x00, 0xe0}},
		Case{4, {0x00, 0x00, 0x00, 0x01, 0x08, 0x00, 0x00, 0x00, 0x00, 0x02, 0x00, 0x00, 0x07}},
		Case{5, {0x00, 0x00, 0x00, 0x01, 0x08, 0x00, 0x00, 0x00, 0x00, 0x23, 0x00, 0x00, 0x00, 0x00, 0x1c}},
		Case{6,
		     {0x00, 0x00, 0x00, 0x01, 0x08, 0x00, 0x00, 0x00, 0x00, 0x23, 0x00, 0x00, 0x00, 0x00, 0x0c, 0x00,
		      0x00, 0x00, 0xe0}},
		Case{8, {0x00, 0x00, 0x00, 0x01, 0x08, 0x00, 0x00, 0x00, 0x00, 0x23, 0x00, 0x00,
			 0x00, 0x00, 0x04, 0xa0, 0x00, 0x00, 0x00, 0x01, 0x80, 0x00, 0x00, 0x1c}});
	CAPTURE(expected.channels);
	CHECK(silentAacPacket({48000, expected.channels, expected.channels}) == expected.packet);
}
