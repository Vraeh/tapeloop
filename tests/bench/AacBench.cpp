// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "Machine.hpp"
#include "Signal.hpp"

#include "decode/FFmpegHeaders.hpp"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/avutil.h>
#include <libavutil/channel_layout.h>
#include <libavutil/error.h>
#include <libavutil/frame.h>
#include <libavutil/log.h>
#include <libavutil/mem.h>
}

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <exception>
#include <functional>
#include <limits>
#include <memory>
#include <new>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

// Measures the CPU time FFmpeg's AAC encoder and decoder take for one stream on one
// thread. Every encode and decode is checked: a broken one would measure nothing.
//
// Usage: tapeloop-aac-bench [seconds of audio], 600 by default.

namespace tapeloop::bench {
namespace {

constexpr int kFrameSamples = 1024;
// What FFmpeg's encoder puts in front of the audio: the first half of the first transform.
constexpr int kPrimingSamples = 1024;
constexpr int kRepetitions = 3;
// Parts of the target rate: outside the first two the encode is broken, and below the
// third the table says that the stream falls short.
constexpr double kMinRate = 0.80;
constexpr double kMaxRate = 1.05;
constexpr double kShortRate = 0.99;
// In dB. The match signal comes back at about 10, and at 7.4 or less one sample late.
constexpr double kMinSnr = 8.0;

struct ContextDeleter {
	void operator()(AVCodecContext *context) const noexcept { avcodec_free_context(&context); }
};
struct FrameDeleter {
	void operator()(AVFrame *frame) const noexcept { av_frame_free(&frame); }
};
struct PacketDeleter {
	void operator()(AVPacket *packet) const noexcept { av_packet_free(&packet); }
};
using ContextPtr = std::unique_ptr<AVCodecContext, ContextDeleter>;
using FramePtr = std::unique_ptr<AVFrame, FrameDeleter>;
using PacketPtr = std::unique_ptr<AVPacket, PacketDeleter>;

struct Seconds {
	double cpu = 0.0;
	double wall = 0.0;
};

class Stopwatch {
public:
	Seconds elapsed() const
	{
		const std::chrono::duration<double> wall = std::chrono::steady_clock::now() - wall_;
		return {threadCpuSeconds() - cpu_, wall.count()};
	}

private:
	std::chrono::steady_clock::time_point wall_ = std::chrono::steady_clock::now();
	double cpu_ = threadCpuSeconds();
};

struct Stream {
	std::vector<uint8_t> config;
	std::vector<PacketPtr> packets;
	Seconds time;
};

struct Case {
	const char *signalName;
	const char *layoutName;
	const Signal &signal;
	int64_t bitRate;
	// Noise does not come back sample by sample: the encoder may replace it with noise of
	// the same energy.
	bool comparable;
};

void check(int code, const char *what)
{
	if (code < 0) {
		std::array<char, AV_ERROR_MAX_STRING_SIZE> text{};
		av_strerror(code, text.data(), text.size());
		throw std::runtime_error(std::string(what) + ": " + text.data());
	}
}

void require(bool condition, std::string_view what)
{
	if (!condition) {
		throw std::runtime_error(std::string(what));
	}
}

template<typename T> T allocated(T pointer)
{
	if (!pointer) {
		throw std::bad_alloc();
	}
	return pointer;
}

ContextPtr makeContext(const AVCodec *codec)
{
	ContextPtr context = allocated(ContextPtr(avcodec_alloc_context3(codec)));
	context->thread_count = 1;
	context->sample_rate = kSampleRate;
	return context;
}

void receivePackets(AVCodecContext *encoder, std::vector<PacketPtr> &packets)
{
	while (true) {
		PacketPtr packet = allocated(PacketPtr(av_packet_alloc()));
		const int code = avcodec_receive_packet(encoder, packet.get());
		if (code == AVERROR(EAGAIN) || code == AVERROR_EOF) {
			return;
		}
		check(code, "encoding");
		packets.push_back(std::move(packet));
	}
}

// The time includes copying the samples into the frames, as a caller has to.
Stream encode(const AVCodec *codec, const Case &test, int64_t frames)
{
	ContextPtr context = makeContext(codec);
	context->sample_fmt = AV_SAMPLE_FMT_FLTP;
	context->time_base = {1, kSampleRate};
	context->bit_rate = test.bitRate;
	context->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
	av_channel_layout_default(&context->ch_layout, static_cast<int>(test.signal.channels()));
	check(avcodec_open2(context.get(), codec, nullptr), "opening the AAC encoder");
	require(context->profile == AV_PROFILE_AAC_LOW, "the encoder is not AAC-LC");
	require(context->frame_size == kFrameSamples && context->initial_padding == kPrimingSamples,
		"the encoder's frames or priming are not 1024 samples");

	FramePtr frame = allocated(FramePtr(av_frame_alloc()));
	frame->format = context->sample_fmt;
	frame->sample_rate = kSampleRate;
	frame->nb_samples = kFrameSamples;
	check(av_channel_layout_copy(&frame->ch_layout, &context->ch_layout), "copying the layout");
	check(av_frame_get_buffer(frame.get(), 0), "allocating the samples");

	Stream stream;
	stream.packets.reserve(static_cast<size_t>(frames) + 1);
	const Stopwatch stopwatch;
	for (int64_t i = 0; i < frames; ++i) {
		check(av_frame_make_writable(frame.get()), "allocating the samples");
		frame->pts = i * kFrameSamples;
		for (size_t channel = 0; channel < test.signal.channels(); ++channel) {
			test.signal.read(channel, frame->pts,
					 {reinterpret_cast<float *>(frame->extended_data[channel]), kFrameSamples});
		}
		check(avcodec_send_frame(context.get(), frame.get()), "encoding");
		receivePackets(context.get(), stream.packets);
	}
	check(avcodec_send_frame(context.get(), nullptr), "finishing the encode");
	receivePackets(context.get(), stream.packets);
	stream.time = stopwatch.elapsed();

	if (context->extradata) {
		stream.config.assign(context->extradata, context->extradata + context->extradata_size);
	}
	return stream;
}

// The stream's rate as a part of the target.
double checkStream(const Stream &stream, const Case &test, int64_t frames)
{
	require(!stream.config.empty(), "the encoder gave no AudioSpecificConfig");
	require(stream.packets.size() == static_cast<size_t>(frames) + 1,
		"the encoder gave " + std::to_string(stream.packets.size()) + " packets for " + std::to_string(frames) +
			" frames");
	int64_t bytes = 0;
	int64_t pts = -kPrimingSamples;
	for (const PacketPtr &packet : stream.packets) {
		require(packet->pts == pts && packet->duration == kFrameSamples && packet->size > 0,
			"a packet is empty or out of its place");
		pts += kFrameSamples;
		bytes += packet->size;
	}
	const double seconds = static_cast<double>(stream.packets.size()) * kFrameSamples / kSampleRate;
	const double rate = static_cast<double>(bytes) * 8.0 / seconds / static_cast<double>(test.bitRate);
	require(rate >= kMinRate && rate <= kMaxRate,
		"the stream has " + std::to_string(rate) + " times the target rate");
	return rate;
}

using FrameHandler = std::function<void(const AVFrame &, int64_t position)>;

// Decodes the stream and returns the time it took. The handler, if any, gets each frame
// with the position of its first sample in the decoder's output.
Seconds decode(const AVCodec *codec, const Stream &stream, const Case &test, int64_t frames,
	       const FrameHandler &handler)
{
	ContextPtr context = makeContext(codec);
	context->extradata =
		allocated(static_cast<uint8_t *>(av_mallocz(stream.config.size() + AV_INPUT_BUFFER_PADDING_SIZE)));
	std::copy(stream.config.begin(), stream.config.end(), context->extradata);
	context->extradata_size = static_cast<int>(stream.config.size());
	check(avcodec_open2(context.get(), codec, nullptr), "opening the AAC decoder");
	FramePtr frame = allocated(FramePtr(av_frame_alloc()));

	int64_t samples = 0;
	const auto receive = [&] {
		int code = 0;
		while ((code = avcodec_receive_frame(context.get(), frame.get())) >= 0) {
			require(frame->format == AV_SAMPLE_FMT_FLTP &&
					frame->ch_layout.nb_channels == static_cast<int>(test.signal.channels()),
				"the decoder changed the format or the channels");
			if (handler) {
				handler(*frame, samples);
			}
			samples += frame->nb_samples;
		}
		if (code != AVERROR(EAGAIN) && code != AVERROR_EOF) {
			check(code, "decoding");
		}
	};
	const Stopwatch stopwatch;
	for (const PacketPtr &packet : stream.packets) {
		check(avcodec_send_packet(context.get(), packet.get()), "decoding");
		receive();
	}
	check(avcodec_send_packet(context.get(), nullptr), "finishing the decode");
	receive();
	const Seconds time = stopwatch.elapsed();
	require(samples == frames * kFrameSamples + kPrimingSamples,
		"the decoder gave " + std::to_string(samples) + " samples for " + std::to_string(frames) + " frames");
	return time;
}

// Decodes the stream against its signal and returns the signal-to-noise ratio, in dB, of
// the channel that has the lowest.
double lowestSnr(const AVCodec *codec, const Stream &stream, const Case &test, int64_t frames)
{
	std::vector<double> power(test.signal.channels());
	std::vector<double> noise(test.signal.channels());
	std::vector<float> original;
	decode(codec, stream, test, frames, [&](const AVFrame &frame, int64_t position) {
		const int64_t skip = std::clamp<int64_t>(kPrimingSamples - position, 0, frame.nb_samples);
		original.resize(static_cast<size_t>(frame.nb_samples - skip));
		for (size_t channel = 0; channel < test.signal.channels(); ++channel) {
			test.signal.read(channel, position + skip - kPrimingSamples, original);
			const std::span<const float> decoded(
				reinterpret_cast<const float *>(frame.extended_data[channel]) + skip, original.size());
			for (size_t i = 0; i < original.size(); ++i) {
				const double error = double{decoded[i]} - double{original[i]};
				power[channel] += double{original[i]} * double{original[i]};
				noise[channel] += error * error;
			}
		}
	});
	double lowest = std::numeric_limits<double>::max();
	for (size_t channel = 0; channel < power.size(); ++channel) {
		require(std::isfinite(noise[channel]), "the decoded audio is not finite");
		lowest = std::min(lowest, 10.0 * std::log10(power[channel] / noise[channel]));
	}
	return lowest;
}

void printRow(const Case &test, const char *work, std::array<Seconds, kRepetitions> times, double minutes,
	      const std::string &note)
{
	std::ranges::sort(times, {}, &Seconds::cpu);
	const Seconds &median = times[kRepetitions / 2];
	std::printf("%-6s %-7s %5lld  %-6s  %8.4f %8.4f %8.4f  %6.2f%%  %8.4f  %s\n", test.signalName, test.layoutName,
		    static_cast<long long>(test.bitRate / 1000), work, median.cpu / minutes,
		    times.front().cpu / minutes, times.back().cpu / minutes, median.cpu / minutes / 60.0 * 100.0,
		    median.wall / minutes, note.c_str());
	std::fflush(stdout);
}

void run(const AVCodec *encoder, const AVCodec *decoder, const Case &test, int64_t frames)
{
	const double minutes = static_cast<double>(frames * kFrameSamples) / kSampleRate / 60.0;
	std::array<Seconds, kRepetitions> times{};
	Stream stream;
	double rate = 0.0;
	for (Seconds &time : times) {
		stream = encode(encoder, test, frames);
		time = stream.time;
		rate = checkStream(stream, test, frames);
	}
	std::array<char, 80> note{};
	std::snprintf(note.data(), note.size(), "%.1f kbps, %.1f%% of the target%s",
		      rate * static_cast<double>(test.bitRate) / 1000.0, rate * 100.0,
		      rate < kShortRate ? ", short of it" : "");
	printRow(test, "encode", times, minutes, note.data());
	for (Seconds &time : times) {
		time = decode(decoder, stream, test, frames, {});
	}
	const double snr = lowestSnr(decoder, stream, test, frames);
	std::snprintf(note.data(), note.size(), "SNR %.1f dB in the worst channel%s", snr,
		      test.comparable ? "" : ", not checked");
	printRow(test, "decode", times, minutes, note.data());
	require(!test.comparable || snr >= kMinSnr, "the decoded audio does not match what was encoded");
}

int64_t framesOf(std::span<char *> arguments)
{
	int seconds = 600;
	if (arguments.size() > 1) {
		const std::string_view text = arguments[1];
		const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), seconds);
		require(arguments.size() == 2 && error == std::errc() && end == text.data() + text.size() &&
				seconds >= 1 && seconds <= 3600,
			"usage: tapeloop-aac-bench [seconds of audio, 1 to 3600]");
	}
	return (int64_t{seconds} * kSampleRate + kFrameSamples - 1) / kFrameSamples;
}

void runAll(std::span<char *> arguments)
{
	const int64_t frames = framesOf(arguments);
	av_log_set_level(AV_LOG_WARNING);
	const AVCodec *encoder = avcodec_find_encoder(AV_CODEC_ID_AAC);
	const AVCodec *decoder = avcodec_find_decoder(AV_CODEC_ID_AAC);
	require(encoder && decoder, "this FFmpeg has no AAC encoder or no AAC decoder");
	require(std::string_view(encoder->name) == "aac" && std::string_view(decoder->name) == "aac",
		"this FFmpeg's first AAC encoder or decoder is not its float one");

	std::printf("CPU:      %s\n", cpuName().c_str());
	std::printf("FFmpeg:   %s\n", av_version_info());
	std::printf("Compiler: %s\n", compilerName().c_str());
	std::printf("Audio:    %.1f s of 48 kHz float planar, one stream, one thread, %d repetitions\n",
		    static_cast<double>(frames * kFrameSamples) / kSampleRate, kRepetitions);
	std::printf("\nCPU and wall time in seconds per minute of audio; core is the median CPU time as a part\n"
		    "of one core, and wall is that of the same repetition.\n\n");
	std::printf("%-6s %-7s %5s  %-6s  %8s %8s %8s  %7s  %8s\n", "signal", "layout", "kbps", "work", "median",
		    "lowest", "highest", "core", "wall");

	struct Layout {
		const char *name;
		size_t channels;
	};
	for (const Layout &layout : {Layout{"stereo", 2}, Layout{"7.1", 8}}) {
		const Signal match = Signal::match(layout.channels);
		const Signal noise = Signal::whiteNoise(layout.channels);
		for (const int64_t perChannel : {96'000, 64'000}) {
			const int64_t bitRate = perChannel * static_cast<int64_t>(layout.channels);
			run(encoder, decoder, {"match", layout.name, match, bitRate, true}, frames);
			run(encoder, decoder, {"noise", layout.name, noise, bitRate, false}, frames);
		}
	}
	std::printf("\nEvery check passed.\n");
}

} // namespace
} // namespace tapeloop::bench

int main(int argc, char **argv)
{
	try {
		tapeloop::bench::runAll({argv, static_cast<size_t>(argc)});
	} catch (const std::exception &error) {
		std::fflush(stdout);
		std::fprintf(stderr, "error: %s\n", error.what());
		return 1;
	}
	return 0;
}
