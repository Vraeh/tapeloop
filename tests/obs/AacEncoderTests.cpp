// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "AllocationCounter.hpp"
#include "FakeAudioEncoder.hpp"

#include "core/AudioRun.hpp"
#include "core/CapturedAudio.hpp"
#include "core/EncoderPolicy.hpp"
#include "decode/AacEncoder.hpp"
#include "decode/FFmpegHeaders.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/channel_layout.h>
#include <libavutil/mem.h>
}

#include <algorithm>
#include <array>
#include <chrono>
#include <climits>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>
#include <numbers>
#include <span>
#include <utility>
#include <vector>

using namespace std::chrono_literals;
using tapeloop::AudioCodec;
using tapeloop::AudioEncodeStatus;
using tapeloop::AudioFormat;
using tapeloop::AudioPacketSink;
using tapeloop::AudioRun;
using tapeloop::EncodedAudioPacket;
using tapeloop::Nanoseconds;
using tapeloop::replayAudioBitrateKbps;
using tapeloop::decode::AacEncoder;
using tapeloop::test::AllocationCounter;
using tapeloop::test::AllocationFailure;
using tapeloop::test::CollectedAudio;
using tapeloop::test::encodeSilence;
using tapeloop::test::kAllocationFailures;
using tapeloop::test::kAllocationHooks;

namespace {

constexpr AudioFormat kStereo{48000, 2, 2};
// Two weeks into the OBS clock, and no whole number of samples or milliseconds.
constexpr Nanoseconds kStart{1'209'600'123'456'789};
constexpr int64_t kPacket = 1024;
constexpr size_t kLfe = 3;

// A plane for each channel.
using Planes = std::vector<std::vector<float>>;

struct Encoded {
	std::shared_ptr<const AudioRun> run;
	std::vector<CollectedAudio::Packet> packets;
};

AudioEncodeStatus encodePart(AacEncoder &encoder, const Planes &audio, size_t first, size_t frames,
			     AudioPacketSink &sink)
{
	std::vector<const float *> planes;
	for (const std::vector<float> &plane : audio) {
		planes.push_back(plane.data() + first);
	}
	return encoder.encode(planes, static_cast<uint32_t>(frames), sink);
}

// A whole run, given to the encoder in calls of 10 ms, as OBS mixes.
Encoded encodeRun(AacEncoder &encoder, const AudioFormat &format, const Planes &audio, Nanoseconds start = kStart)
{
	CollectedAudio collected;
	REQUIRE(encoder.start(format, start) == AudioEncodeStatus::Ok);
	Encoded encoded{encoder.run(), {}};
	const size_t frames = audio.front().size();
	const size_t call = format.sampleRate / 100;
	for (size_t at = 0; at < frames; at += call) {
		REQUIRE(encodePart(encoder, audio, at, std::min(call, frames - at), collected) ==
			AudioEncodeStatus::Ok);
	}
	REQUIRE(encoder.finish(collected) == AudioEncodeStatus::Ok);
	encoded.packets = std::move(collected.packets);
	return encoded;
}

struct ContextDeleter {
	void operator()(AVCodecContext *context) const noexcept { avcodec_free_context(&context); }
};
struct PacketDeleter {
	void operator()(AVPacket *packet) const noexcept { av_packet_free(&packet); }
};
struct FrameDeleter {
	void operator()(AVFrame *frame) const noexcept { av_frame_free(&frame); }
};

struct Decoded {
	// All that the packets decode to, the priming too, which is the first packet.
	Planes planes;
	// How the decoder names the layout, 0 for one without a name.
	uint64_t mask = 0;
};

Decoded decodeRun(const Encoded &encoded)
{
	const AVCodec *codec = avcodec_find_decoder(AV_CODEC_ID_AAC);
	REQUIRE(codec != nullptr);
	const std::unique_ptr<AVCodecContext, ContextDeleter> context(avcodec_alloc_context3(codec));
	const std::unique_ptr<AVPacket, PacketDeleter> packet(av_packet_alloc());
	const std::unique_ptr<AVFrame, FrameDeleter> frame(av_frame_alloc());
	const std::vector<uint8_t> &config = encoded.run->config;
	context->extradata = static_cast<uint8_t *>(av_mallocz(config.size() + AV_INPUT_BUFFER_PADDING_SIZE));
	REQUIRE(context->extradata != nullptr);
	std::memcpy(context->extradata, config.data(), config.size());
	context->extradata_size = static_cast<int>(config.size());
	REQUIRE(avcodec_open2(context.get(), codec, nullptr) == 0);

	Decoded decoded;
	decoded.planes.resize(encoded.run->format.channels);
	for (const CollectedAudio::Packet &from : encoded.packets) {
		REQUIRE(av_new_packet(packet.get(), static_cast<int>(from.data.size())) == 0);
		std::memcpy(packet->data, from.data.data(), from.data.size());
		REQUIRE(avcodec_send_packet(context.get(), packet.get()) == 0);
		av_packet_unref(packet.get());
		REQUIRE(avcodec_receive_frame(context.get(), frame.get()) == 0);
		REQUIRE(frame->format == AV_SAMPLE_FMT_FLTP);
		REQUIRE(frame->nb_samples == kPacket);
		REQUIRE(frame->sample_rate == static_cast<int>(encoded.run->format.sampleRate));
		REQUIRE(frame->ch_layout.nb_channels == static_cast<int>(decoded.planes.size()));
		decoded.mask = frame->ch_layout.order == AV_CHANNEL_ORDER_NATIVE ? frame->ch_layout.u.mask : 0;
		for (size_t i = 0; i < decoded.planes.size(); ++i) {
			const auto *samples = reinterpret_cast<const float *>(frame->data[i]);
			decoded.planes[i].insert(decoded.planes[i].end(), samples, samples + kPacket);
		}
	}
	return decoded;
}

std::vector<float> tone(double frequency, double amplitude, uint32_t sampleRate, size_t frames)
{
	std::vector<float> samples(frames);
	for (size_t i = 0; i < frames; ++i) {
		samples[i] = static_cast<float>(
			amplitude * std::sin(2.0 * std::numbers::pi * frequency * static_cast<double>(i) / sampleRate));
	}
	return samples;
}

// The amplitude of one frequency in these samples.
double amplitudeOf(double frequency, std::span<const float> samples, uint32_t sampleRate)
{
	double real = 0.0;
	double imaginary = 0.0;
	for (size_t i = 0; i < samples.size(); ++i) {
		const double angle = 2.0 * std::numbers::pi * frequency * static_cast<double>(i) / sampleRate;
		// A window that lets no tone leak into another.
		const double window = 1.0 - std::cos(2.0 * std::numbers::pi * static_cast<double>(i) /
						     static_cast<double>(samples.size()));
		real += window * samples[i] * std::cos(angle);
		imaginary += window * samples[i] * std::sin(angle);
	}
	return 2.0 * std::hypot(real, imaginary) / static_cast<double>(samples.size());
}

Planes silence(uint32_t channels, size_t frames)
{
	return Planes(channels, std::vector<float>(frames));
}

// Tones and noise, another for each channel, that keep the encoder busy.
Planes program(uint32_t channels, uint32_t sampleRate, size_t frames)
{
	Planes planes;
	uint32_t state = 1;
	for (uint32_t i = 0; i < channels; ++i) {
		std::vector<float> plane = tone(200.0 + 170.0 * i, 0.3, sampleRate, frames);
		for (float &sample : plane) {
			state = state * 1'664'525 + 1'013'904'223;
			sample += 0.1f * (static_cast<float>(state >> 16) / 32768.0f - 1.0f);
		}
		planes.push_back(std::move(plane));
	}
	return planes;
}

} // namespace

TEST_CASE("Every channel of OBS's layouts comes back as itself")
{
	struct Case {
		uint32_t layout;
		// The channelConfiguration of the AudioSpecificConfig, and what FFmpeg decodes
		// it as.
		int number;
		uint64_t mask;
		// Whether the channel after the first three goes as an LFE.
		bool lfe;
	};
	const Case expected =
		GENERATE(Case{1, 1, AV_CH_LAYOUT_MONO, false}, Case{2, 2, AV_CH_LAYOUT_STEREO, false},
			 Case{3, 3, AV_CH_LAYOUT_SURROUND, false}, Case{4, 4, AV_CH_LAYOUT_4POINT0, false},
			 Case{5, 5, AV_CH_LAYOUT_5POINT0_BACK, false}, Case{6, 6, AV_CH_LAYOUT_5POINT1_BACK, true},
			 Case{8, 7, AV_CH_LAYOUT_7POINT1, true});
	const uint32_t sampleRate = GENERATE(44100u, 48000u);
	CAPTURE(expected.layout, sampleRate);
	const AudioFormat format{sampleRate, expected.layout, expected.layout};
	std::vector<double> frequencies;
	Planes audio;
	for (size_t i = 0; i < format.channels; ++i) {
		// An LFE of AAC holds only the lowest frequencies.
		const bool low = expected.lfe && i == kLfe;
		frequencies.push_back(low ? 90.0 : 700.0 + 430.0 * static_cast<double>(i));
		audio.push_back(tone(frequencies.back(), 0.2, sampleRate, sampleRate));
	}

	AacEncoder encoder;
	const Encoded encoded = encodeRun(encoder, format, audio);
	CHECK(encoded.run->codec == AudioCodec::AacLc);
	CHECK(encoded.run->format == format);
	CHECK(encoded.run->start == kStart);
	const std::vector<uint8_t> &config = encoded.run->config;
	REQUIRE(config.size() == 5);
	CHECK(config[0] >> 3 == 2);
	CHECK((config[1] >> 3 & 0xf) == expected.number);

	const Decoded decoded = decodeRun(encoded);
	CHECK(decoded.mask == expected.mask);
	for (size_t plane = 0; plane < format.channels; ++plane) {
		// Half a second, away from where the tones start and end.
		const std::span<const float> samples =
			std::span(decoded.planes[plane]).subspan(sampleRate / 4, sampleRate / 2);
		for (size_t i = 0; i < format.channels; ++i) {
			CAPTURE(plane, i);
			const double amplitude = amplitudeOf(frequencies[i], samples, sampleRate);
			CHECK(std::abs(amplitude - (i == plane ? 0.2 : 0.0)) < 0.01);
		}
	}
}

TEST_CASE("A click comes back at its time within a sample")
{
	const uint32_t sampleRate = GENERATE(44100u, 48000u);
	// In the first frame, on either side of a border between two, and in the last one,
	// which is short.
	const size_t at = GENERATE(size_t{0}, size_t{700}, size_t{4095}, size_t{4096}, size_t{9900});
	CAPTURE(sampleRate, at);
	Planes audio = silence(2, 10'000);
	audio[0][at] = 0.9f;
	audio[1][at] = 0.9f;

	AacEncoder encoder;
	const Encoded encoded = encodeRun(encoder, {sampleRate, 2, 2}, audio);
	const Decoded decoded = decodeRun(encoded);
	const Nanoseconds sample{1'000'000'000 / sampleRate};
	for (const std::vector<float> &plane : decoded.planes) {
		const auto loudest = std::max_element(plane.begin(), plane.end(),
						      [](float a, float b) { return std::abs(a) < std::abs(b); });
		CHECK(std::abs(*loudest) > 0.5f);
		const auto index = static_cast<size_t>(loudest - plane.begin());
		const CollectedAudio::Packet &packet = encoded.packets[index / 1024];
		CHECK_FALSE(packet.preroll);
		CHECK(index % 1024 < packet.samples);
		const Nanoseconds heard = packet.time + static_cast<int64_t>(index % 1024) * sample;
		const Nanoseconds clicked = kStart + Nanoseconds{static_cast<int64_t>(at) * 1'000'000'000 / sampleRate};
		CHECK(std::chrono::abs(heard - clicked) <= sample);
	}
}

TEST_CASE("The packets of a run play what went in and no more")
{
	struct Case {
		uint32_t frames;
		// Before finish() and in all.
		size_t before;
		size_t after;
		uint32_t last;
	};
	const Case expected = GENERATE(Case{0, 0, 0, 0}, Case{1, 0, 2, 1}, Case{1023, 0, 2, 1023},
				       Case{1024, 0, 2, 1024}, Case{1025, 0, 3, 1}, Case{2047, 0, 3, 1023},
				       Case{2048, 1, 3, 1024}, Case{2049, 1, 4, 1}, Case{5000, 3, 6, 904});
	const uint32_t sampleRate = GENERATE(44100u, 48000u);
	CAPTURE(expected.frames, sampleRate);
	AacEncoder encoder;
	CollectedAudio audio;
	REQUIRE(encoder.start({sampleRate, 2, 2}, kStart) == AudioEncodeStatus::Ok);
	REQUIRE(encodeSilence(encoder, expected.frames, audio) == AudioEncodeStatus::Ok);
	CHECK(audio.packets.size() == expected.before);
	CHECK(encoder.run() != nullptr);

	REQUIRE(encoder.finish(audio) == AudioEncodeStatus::Ok);
	CHECK(encoder.run() == nullptr);
	REQUIRE(audio.packets.size() == expected.after);
	int64_t next = -kPacket;
	for (const CollectedAudio::Packet &packet : audio.packets) {
		CHECK(packet.preroll == (next < 0));
		CHECK(packet.time == kStart + Nanoseconds{next * 1'000'000'000 / sampleRate});
		CHECK_FALSE(packet.data.empty());
		next += packet.samples;
	}
	if (!audio.packets.empty()) {
		CHECK(next == expected.frames);
		CHECK(audio.packets.front().samples == kPacket);
		CHECK(audio.packets.back().samples == expected.last);
	}
}

TEST_CASE("The AAC packets do not depend on how the audio is cut up")
{
	const Planes audio = program(2, 48000, 10'000);
	AacEncoder encoder;
	const std::vector<CollectedAudio::Packet> whole = encodeRun(encoder, kStereo, audio).packets;
	REQUIRE(whole.size() == 11);

	const std::vector<size_t> calls = GENERATE(std::vector<size_t>{10'000}, std::vector<size_t>{9'999, 1},
						   std::vector<size_t>{1, 479, 0, 1024, 1025, 3, 5000, 1023, 1445},
						   std::vector<size_t>(625, 16));
	CollectedAudio collected;
	REQUIRE(encoder.start(kStereo, kStart) == AudioEncodeStatus::Ok);
	size_t at = 0;
	for (const size_t frames : calls) {
		REQUIRE(encodePart(encoder, audio, at, frames, collected) == AudioEncodeStatus::Ok);
		at += frames;
	}
	REQUIRE(at == 10'000);
	REQUIRE(encoder.finish(collected) == AudioEncodeStatus::Ok);
	CHECK(collected.packets == whole);
}

TEST_CASE("A second AAC run has nothing of the first")
{
	constexpr AudioFormat kMono{44100, 1, 1};
	const Planes audio = program(1, 44100, 5'000);
	AacEncoder fresh;
	const Encoded alone = encodeRun(fresh, kMono, audio, 1s);

	AacEncoder encoder;
	CollectedAudio collected;
	REQUIRE(encoder.start(kStereo, kStart) == AudioEncodeStatus::Ok);
	const std::shared_ptr<const AudioRun> first = encoder.run();
	REQUIRE(encodePart(encoder, program(2, 48000, 3'500), 0, 3'500, collected) == AudioEncodeStatus::Ok);
	CHECK(collected.packets.size() == 2);
	if (GENERATE(true, false)) {
		REQUIRE(encoder.finish(collected) == AudioEncodeStatus::Ok);
		CHECK(collected.packets.size() == 5);
	}
	const Encoded second = encodeRun(encoder, kMono, audio, 1s);

	CHECK(second.run->format == kMono);
	CHECK(second.run->start == 1s);
	CHECK(second.run->config == alone.run->config);
	CHECK(second.packets == alone.packets);
	CHECK(first->format == kStereo);
	CHECK(first->start == kStart);
	CHECK(first->config != second.run->config);
}

TEST_CASE("The AAC of a layout takes the bitrate that is planned for it")
{
	const uint32_t layout = GENERATE(1u, 2u, 3u, 4u, 5u, 6u, 8u);
	const uint32_t sampleRate = GENERATE(44100u, 48000u);
	CAPTURE(layout, sampleRate);
	constexpr size_t kSeconds = 5;
	AacEncoder encoder;
	const Encoded encoded =
		encodeRun(encoder, {sampleRate, layout, layout}, program(layout, sampleRate, kSeconds * sampleRate));
	size_t bytes = 0;
	for (const CollectedAudio::Packet &packet : encoded.packets) {
		bytes += packet.data.size();
	}
	const double kbps = static_cast<double>(bytes) * 8.0 / 1000.0 / static_cast<double>(kSeconds);
	const auto planned = static_cast<double>(replayAudioBitrateKbps(layout));
	CAPTURE(kbps, planned);
	CHECK(kbps < planned * 1.05);
	CHECK(kbps > planned * 0.9);
}

TEST_CASE("The AAC encoder refuses a format it does not have")
{
	const AudioFormat refused = GENERATE(AudioFormat{44056, 2, 2}, AudioFormat{0, 2, 2}, AudioFormat{192000, 2, 2},
					     AudioFormat{48000, 7, 7}, AudioFormat{48000, 3, 2},
					     AudioFormat{48000, 0, 0});
	CAPTURE(refused.sampleRate, refused.channels, refused.layout);
	AacEncoder encoder;
	CollectedAudio audio;
	CHECK(encoder.start(refused, kStart) == AudioEncodeStatus::Unsupported);
	CHECK(encoder.run() == nullptr);

	// In place of a run too, which is over.
	REQUIRE(encoder.start(kStereo, kStart) == AudioEncodeStatus::Ok);
	CHECK(encoder.start(refused, kStart) == AudioEncodeStatus::Unsupported);
	CHECK(encoder.run() == nullptr);
	CHECK(encodeSilence(encoder, 5000, audio) == AudioEncodeStatus::Failed);
	CHECK(encoder.finish(audio) == AudioEncodeStatus::Failed);
	CHECK(audio.packets.empty());

	REQUIRE(encoder.start(kStereo, kStart) == AudioEncodeStatus::Ok);
	CHECK(encoder.run() != nullptr);
}

TEST_CASE("A failed call to the AAC encoder ends the run")
{
	AacEncoder encoder;
	CollectedAudio audio;
	CHECK(encoder.run() == nullptr);
	CHECK(encodeSilence(encoder, 1024, audio) == AudioEncodeStatus::Failed);
	CHECK(encoder.finish(audio) == AudioEncodeStatus::Failed);

	// These two stop before FFmpeg, which has no packet to make of so few samples.
	SECTION("with a plane short")
	{
		REQUIRE(encoder.start(kStereo, kStart) == AudioEncodeStatus::Ok);
		CHECK(encodePart(encoder, silence(1, 100), 0, 100, audio) == AudioEncodeStatus::Failed);
	}
	SECTION("with a plane too many")
	{
		REQUIRE(encoder.start(kStereo, kStart) == AudioEncodeStatus::Ok);
		CHECK(encodePart(encoder, silence(3, 100), 0, 100, audio) == AudioEncodeStatus::Failed);
	}
	SECTION("with samples that are not finite")
	{
		const float broken =
			GENERATE(std::numeric_limits<float>::quiet_NaN(), std::numeric_limits<float>::infinity());
		Planes samples = silence(2, 5000);
		samples[1][500] = broken;
		REQUIRE(encoder.start(kStereo, kStart) == AudioEncodeStatus::Ok);
		CHECK(encodePart(encoder, samples, 0, 5000, audio) == AudioEncodeStatus::Failed);
	}
	SECTION("with samples that are not finite, found at the end")
	{
		Planes samples = silence(2, 700);
		samples[0][500] = std::numeric_limits<float>::quiet_NaN();
		REQUIRE(encoder.start(kStereo, kStart) == AudioEncodeStatus::Ok);
		REQUIRE(encodePart(encoder, samples, 0, 700, audio) == AudioEncodeStatus::Ok);
		CHECK(encoder.finish(audio) == AudioEncodeStatus::Failed);
	}
	CHECK(encoder.run() == nullptr);
	CHECK(encodeSilence(encoder, 1024, audio) == AudioEncodeStatus::Failed);
	CHECK(encoder.finish(audio) == AudioEncodeStatus::Failed);

	// The next run is as good as any.
	const Encoded next = encodeRun(encoder, kStereo, silence(2, 5000));
	CHECK(next.packets.size() == 6);
}

TEST_CASE("The AAC encoder reports that memory ran out")
{
	AacEncoder encoder;
	CollectedAudio audio;

	SECTION("for FFmpeg, on opening")
	{
		av_max_alloc(4096);
		const AudioEncodeStatus status = encoder.start(kStereo, kStart);
		av_max_alloc(INT_MAX);
		CHECK(status == AudioEncodeStatus::OutOfMemory);
	}
	SECTION("for FFmpeg, on encoding")
	{
		REQUIRE(encoder.start(kStereo, kStart) == AudioEncodeStatus::Ok);
		av_max_alloc(16);
		const AudioEncodeStatus status = encodeSilence(encoder, 5000, audio);
		av_max_alloc(INT_MAX);
		CHECK(status == AudioEncodeStatus::OutOfMemory);
	}
	SECTION("for the run")
	{
		if (!kAllocationFailures) {
			return;
		}
		size_t failed = 0;
		AudioEncodeStatus status = AudioEncodeStatus::Failed;
		bool triggered = true;
		while (triggered) {
			const AllocationFailure failure(failed);
			status = encoder.start(kStereo, kStart);
			triggered = failure.triggered();
			if (triggered) {
				++failed;
				CHECK(status == AudioEncodeStatus::OutOfMemory);
				CHECK(encoder.run() == nullptr);
			}
		}
		CHECK(failed > 0);
		CHECK(status == AudioEncodeStatus::Ok);
		return;
	}
	CHECK(encoder.run() == nullptr);
	CHECK(encoder.start(kStereo, kStart) == AudioEncodeStatus::Ok);
}

TEST_CASE("The AAC encoder allocates nothing of ours once it runs")
{
	if (!kAllocationHooks) {
		return;
	}
	class Count final : public AudioPacketSink {
	public:
		void take(const EncodedAudioPacket &) noexcept override { ++packets; }
		size_t packets = 0;
	};
	const Planes audio = program(2, 48000, 480);
	const std::array<const float *, 2> planes{audio[0].data(), audio[1].data()};
	AacEncoder encoder;
	Count sink;
	REQUIRE(encoder.start(kStereo, kStart) == AudioEncodeStatus::Ok);

	int failed = 0;
	size_t allocations = 0;
	{
		const AllocationCounter counter;
		for (int i = 0; i < 1000; ++i) {
			if (encoder.encode(planes, 480, sink) != AudioEncodeStatus::Ok) {
				++failed;
			}
		}
		allocations = counter.count();
	}
	CHECK(failed == 0);
	CHECK(sink.packets == 467);
	CHECK(allocations == 0);
}
