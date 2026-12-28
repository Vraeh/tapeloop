// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "core/AacConfig.hpp"

#include <algorithm>
#include <span>
#include <utility>

namespace tapeloop {

namespace {

// In the order of their samplingFrequencyIndex.
constexpr std::array<uint32_t, 13> kSampleRates{96000, 88200, 64000, 48000, 44100, 32000, 24000,
						22050, 16000, 12000, 11025, 8000,  7350};

// The syntactic elements of a packet, by their id_syn_ele.
enum class Element : uint8_t { SingleChannel = 0, ChannelPair = 1, Lfe = 3, End = 7 };

// Those of each channelConfiguration, in the order it fixes.
constexpr std::array kMono{Element::SingleChannel};
constexpr std::array kStereo{Element::ChannelPair};
constexpr std::array k3Channels{Element::SingleChannel, Element::ChannelPair};
constexpr std::array k4Channels{Element::SingleChannel, Element::ChannelPair, Element::SingleChannel};
constexpr std::array k5Channels{Element::SingleChannel, Element::ChannelPair, Element::ChannelPair};
constexpr std::array k6Channels{Element::SingleChannel, Element::ChannelPair, Element::ChannelPair, Element::Lfe};
constexpr std::array k8Channels{Element::SingleChannel, Element::ChannelPair, Element::ChannelPair,
				Element::ChannelPair, Element::Lfe};

std::span<const Element> elementsOf(uint32_t channels)
{
	switch (channels) {
	case 1:
		return kMono;
	case 2:
		return kStereo;
	case 3:
		return k3Channels;
	case 4:
		return k4Channels;
	case 5:
		return k5Channels;
	case 6:
		return k6Channels;
	default:
		return k8Channels;
	}
}

class BitWriter {
public:
	void put(uint32_t value, int bits)
	{
		for (int bit = bits - 1; bit >= 0; --bit) {
			if (used_ == 0) {
				bytes_.push_back(0);
			}
			bytes_.back() = static_cast<uint8_t>(bytes_.back() | (value >> bit & 1) << (7 - used_));
			used_ = (used_ + 1) % 8;
		}
	}

	std::vector<uint8_t> take() { return std::move(bytes_); }

private:
	std::vector<uint8_t> bytes_;
	int used_ = 0;
};

// Zeros: a long window of the sine shape, no scale factor bands and no prediction.
constexpr int kIcsInfoBits = 11;
// Zeros too, in a channel without bands: the global gain, and no pulses, TNS or gain control.
constexpr int kChannelBits = 8 + 3;

} // namespace

std::optional<std::array<uint8_t, 5>> aacLcConfig(const AudioFormat &format) noexcept
{
	const auto rateIndex = static_cast<uint32_t>(
		std::find(kSampleRates.begin(), kSampleRates.end(), format.sampleRate) - kSampleRates.begin());
	if (!format.valid() || rateIndex == kSampleRates.size()) {
		return std::nullopt;
	}
	constexpr uint32_t kAacLc = 2;
	// The channelConfiguration is the number of channels, except that 7 is 7.1.
	const uint32_t channels = format.channels == 8 ? 7 : format.channels;
	// 5 bits, 4 and 4. The three left say 1024 samples, no core coder and no extension.
	const uint32_t bits = kAacLc << 11 | rateIndex << 7 | channels << 3;
	// The sync word 0x2b7 in 11 bits, the 5 of SBR and a zero, which says it is absent.
	return std::array<uint8_t, 5>{static_cast<uint8_t>(bits >> 8), static_cast<uint8_t>(bits & 0xff), 0x56, 0xe5,
				      0x00};
}

std::vector<uint8_t> silentAacPacket(const AudioFormat &format)
{
	BitWriter bits;
	std::array<uint32_t, 4> tags{};
	for (const Element element : elementsOf(format.channels)) {
		const auto id = static_cast<uint32_t>(element);
		bits.put(id, 3);
		bits.put(tags[id]++, 4);
		if (element == Element::ChannelPair) {
			// A common window, and no mid/side stereo in it.
			bits.put(1, 1);
			bits.put(0, kIcsInfoBits + 2);
			bits.put(0, 2 * kChannelBits);
		} else {
			bits.put(0, kChannelBits + kIcsInfoBits);
		}
	}
	bits.put(static_cast<uint32_t>(Element::End), 3);
	return bits.take();
}

} // namespace tapeloop
