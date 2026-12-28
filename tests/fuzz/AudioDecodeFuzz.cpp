// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "core/AacConfig.hpp"
#include "core/AudioBlock.hpp"
#include "core/AudioDecoder.hpp"
#include "core/AudioRun.hpp"
#include "core/AudioSlice.hpp"
#include "core/CapturedAudio.hpp"
#include "decode/AacDecoder.hpp"
#include "decode/FFmpegVersion.hpp"

#include "FuzzInput.hpp"
#include "ReplayDamage.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <memory>
#include <span>
#include <utility>
#include <vector>

using tapeloop::aacLcConfig;
using tapeloop::AudioBlockBuilder;
using tapeloop::AudioCodec;
using tapeloop::AudioDecodeStatus;
using tapeloop::AudioDecoder;
using tapeloop::AudioRun;
using tapeloop::AudioSlice;
using tapeloop::DecodedAudio;
using tapeloop::DecodedAudioSink;
using tapeloop::EncodedAudioPacket;
using tapeloop::Nanoseconds;
using tapeloop::decode::AacDecoder;
using tapeloop::fuzz::damage;
using tapeloop::fuzz::FuzzInput;
using tapeloop::fuzz::require;

namespace {

// Each packet can take another decoder of FFmpeg's, and opening those is most of the time an
// input takes.
constexpr size_t kMaxPackets = 8;
constexpr uint32_t kPacketSamples = 1024;

constexpr std::array<uint32_t, 7> kLayouts{1, 2, 3, 4, 5, 6, 8};
constexpr std::array<uint32_t, 13> kSampleRates{96000, 88200, 64000, 48000, 44100, 32000, 24000,
						22050, 16000, 12000, 11025, 8000,  7350};

// Most inputs get a format of AAC and the configuration for it, because with any other no
// packet gets as far as FFmpeg.
std::shared_ptr<const AudioRun> readRun(FuzzInput &input)
{
	AudioRun run;
	const int kind = input.byte() % 16;
	const uint32_t layout = kLayouts[input.byte() % kLayouts.size()];
	run.format = {kSampleRates[input.byte() % kSampleRates.size()], layout, layout};
	if (kind == 1) {
		run.format.sampleRate = static_cast<uint32_t>(input.u64());
		run.format.channels = input.byte();
	}
	if (const auto config = aacLcConfig(run.format)) {
		run.config.assign(config->begin(), config->end());
	}
	if (kind == 2) {
		const std::span<const uint8_t> config = input.bytes(input.byte() % 16);
		run.config.assign(config.begin(), config.end());
	} else if (kind == 3) {
		damage(input, run.config);
	} else if (kind == 4) {
		run.codec = static_cast<AudioCodec>(input.byte());
	}
	return std::make_shared<const AudioRun>(std::move(run));
}

// The packets of a slice, each in memory of its own so that ASan sees a read past its end.
struct Packets {
	std::vector<std::vector<uint8_t>> data;
	AudioSlice slice;
};

Packets readPackets(FuzzInput &input, const std::shared_ptr<const AudioRun> &run)
{
	Packets packets;
	for (size_t i = 0; i < kMaxPackets && !input.empty(); ++i) {
		const uint8_t flags = input.byte();
		EncodedAudioPacket packet;
		packet.preroll = (flags & 1) != 0;
		packet.samples = (flags & 2) != 0 ? static_cast<uint32_t>(input.below(kPacketSamples + 2))
						  : kPacketSamples;
		packet.time = Nanoseconds{(flags & 4) != 0 ? input.i64() : static_cast<int64_t>(i)};
		if ((flags & 8) != 0 && i > 0) {
			std::vector<uint8_t> earlier = packets.data[input.byte() % i];
			damage(input, earlier);
			packets.data.push_back(std::move(earlier));
		} else {
			const size_t low = input.byte();
			const std::span<const uint8_t> data = input.bytes(low | size_t{input.byte()} << 8);
			packets.data.emplace_back(data.begin(), data.end());
		}
		packet.data = packets.data.back();
		packets.slice.packets.push_back(packet);
	}
	// The slice has its run from a block, whatever is in that.
	const std::array<uint8_t, 1> byte{};
	AudioBlockBuilder builder;
	builder.setRun(run);
	builder.append({byte, Nanoseconds{0}, kPacketSamples, false});
	packets.slice.blocks.push_back(builder.snapshot());
	return packets;
}

// Holds what a slice gives out to what DecodedAudio promises, and keeps it.
class CheckedSink final : public DecodedAudioSink {
public:
	explicit CheckedSink(const AudioSlice &slice) : slice_(slice) { skipPreroll(); }

	void take(const DecodedAudio &audio) noexcept override
	{
		require(done_ < slice_.packets.size());
		const EncodedAudioPacket &packet = slice_.packets[done_];
		require(audio.time == packet.time);
		require(audio.frames == packet.samples);
		require(audio.frames >= 1 && audio.frames <= kPacketSamples);
		require(audio.format == slice_.run()->format);
		require(audio.planes.size() == audio.format.channels);
		for (const float *plane : audio.planes) {
			const std::span<const float> samples(plane, audio.frames);
			require(std::ranges::all_of(samples, [](float sample) { return std::isfinite(sample); }));
			samples_.insert(samples_.end(), samples.begin(), samples.end());
		}
		++done_;
		skipPreroll();
	}

	// How many packets there are up to the next one to be heard.
	size_t done() const noexcept { return done_; }
	std::vector<float> takeSamples() noexcept { return std::move(samples_); }

private:
	void skipPreroll() noexcept
	{
		while (done_ < slice_.packets.size() && slice_.packets[done_].preroll) {
			++done_;
		}
	}

	const AudioSlice &slice_;
	size_t done_ = 0;
	std::vector<float> samples_;
};

struct Decoded {
	AudioDecodeStatus status = AudioDecodeStatus::Ok;
	std::vector<float> samples;

	bool operator==(const Decoded &) const = default;
};

Decoded decode(AudioDecoder &decoder, const AudioSlice &slice)
{
	const AudioRun &run = *slice.run();
	const auto config = aacLcConfig(run.format);
	const bool supported = run.codec == AudioCodec::AacLc && config && std::ranges::equal(run.config, *config);

	CheckedSink sink(slice);
	const AudioDecodeStatus status = decoder.decode(slice, sink);
	if (slice.empty()) {
		require(status == AudioDecodeStatus::Ok);
	} else if (!supported) {
		require(status == AudioDecodeStatus::Unsupported);
	} else {
		require(status == AudioDecodeStatus::Ok || status == AudioDecodeStatus::InvalidData);
	}
	require(status != AudioDecodeStatus::Ok || sink.done() == slice.packets.size());
	Decoded decoded{status, sink.takeSamples()};
	require(status != AudioDecodeStatus::Unsupported || decoded.samples.empty());
	return decoded;
}

} // namespace

extern "C" int LLVMFuzzerInitialize(int *, char ***)
{
	// FFmpeg reports every broken packet, which would bury what the fuzzer prints.
	tapeloop::decode::quietFFmpegLog();
	return 0;
}

// A slice whose packets are the input's own, real ones in the seeds, damaged and flagged as
// the input says, decoded by FFmpeg. Whatever they hold, what comes out is as the format says
// and finite, and nothing reads or writes outside its memory. The slice and the end of it are
// decoded in both orders: neither changes what the other gives.
extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
	FuzzInput input(data, size);
	const std::shared_ptr<const AudioRun> run = readRun(input);
	const size_t tailPick = input.byte();
	const Packets packets = readPackets(input, run);
	const AudioSlice &whole = packets.slice;
	const size_t tailStart = tailPick % (whole.packets.size() + 1);
	AudioSlice tail = whole;
	tail.packets.erase(tail.packets.begin(), std::next(tail.packets.begin(), static_cast<ptrdiff_t>(tailStart)));

	AacDecoder wholeFirst;
	const Decoded wholeAlone = decode(wholeFirst, whole);
	const Decoded tailAfter = decode(wholeFirst, tail);
	AacDecoder tailFirst;
	const Decoded tailAlone = decode(tailFirst, tail);
	const Decoded wholeAfter = decode(tailFirst, whole);
	require(wholeAlone == wholeAfter);
	require(tailAlone == tailAfter);

	// Pre-roll after a packet that was heard starts over, so there the end of the slice is
	// the same as by itself.
	const bool startsOver = tailStart > 0 && !tail.empty() && tail.packets.front().preroll &&
				!whole.packets[tailStart - 1].preroll;
	if (startsOver && wholeAlone.status == AudioDecodeStatus::Ok) {
		require(tailAlone.status == AudioDecodeStatus::Ok);
		require(std::ranges::equal(std::span(wholeAlone.samples).last(tailAlone.samples.size()),
					   tailAlone.samples));
	}
	return 0;
}
