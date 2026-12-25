// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "../core/NalUnitWriter.hpp"
#include "../core/StoredReplays.hpp"
#include "../core/TempDirectory.hpp"
#include "AllocationCounter.hpp"
#include "ClipDecoder.hpp"
#include "LogCounter.hpp"
#include "Mp4Reader.hpp"
#ifdef __linux__
#include "NoNewThreads.hpp"
#endif
#include "ObsFixture.hpp"
#include "TestPattern.hpp"

#include "core/DecodePlanner.hpp"
#include "core/FileIo.hpp"
#include "core/ReplayExport.hpp"
#include "core/ReplayWriter.hpp"
#include "core/SourceBuffer.hpp"
#include "decode/FFmpegDecoder.hpp"
#include "decode/FFmpegHeaders.hpp"
#include "decode/FFmpegLog.hpp"
#include "decode/FFmpegVersion.hpp"
#include "decode/Mp4Writer.hpp"
#include "obs/DecoderLog.hpp"
#include "obs/SourceCapture.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <obs.hpp>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/avutil.h>
#include <libavutil/log.h>
#include <libavutil/mathematics.h>
#include <libavutil/mem.h>
}

#include <algorithm>
#include <atomic>
#include <chrono>
#include <climits>
#include <cstdarg>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <initializer_list>
#include <iterator>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using namespace std::chrono_literals;
using tapeloop::Clip;
using tapeloop::CodecConfig;
using tapeloop::DecodedFrame;
using tapeloop::DecodePlanner;
using tapeloop::DecodeStatus;
using tapeloop::EncodedPacket;
using tapeloop::Gop;
using tapeloop::GopBuilder;
using tapeloop::Nanoseconds;
using tapeloop::PlayDirection;
using tapeloop::SourceBuffer;
using tapeloop::VideoCodec;
using tapeloop::decode::FFmpegDecoder;
using tapeloop::decode::Mp4Writer;
using tapeloop::decode::ColorMatrix;
using tapeloop::decode::Picture;
using tapeloop::obs::SourceCapture;
using tapeloop::obs::StartResult;
using tapeloop::test::annexBUnits;
using tapeloop::test::createTestPattern;
using tapeloop::test::LogCounter;
using tapeloop::test::Mp4Edit;
using tapeloop::test::Mp4Sample;
using tapeloop::test::Mp4Track;
using tapeloop::test::ObsFixture;
using tapeloop::test::waitFor;

namespace {

constexpr Nanoseconds kFrameInterval{33'333'333};
const std::string kHevcPattern = std::string(TAPELOOP_TEST_DATA_DIR) + "/hevc-pattern.bin";
const std::string kHevcFullRange601 = std::string(TAPELOOP_TEST_DATA_DIR) + "/hevc-pattern-full-601.bin";
const std::string kHevcMain10 = std::string(TAPELOOP_TEST_DATA_DIR) + "/hevc-pattern-main10.bin";

// What decodes without a device, and the one thread that decodes with one.
constexpr int kThreadCounts[] = {2, 1};

// A frame of a clip: when it shows, and the number the test pattern drew into it.
struct Expected {
	Nanoseconds time{0};
	uint32_t number = 0;
};

struct RecordedPacket {
	std::vector<uint8_t> data;
	bool keyframe = false;
};

// Packets written by tests/obs/data/make-hevc-pattern.py; frame n shows the number n.
struct RecordedRun {
	CodecConfig config;
	std::vector<RecordedPacket> packets;
};

RecordedRun loadRecordedRun(const std::string &path)
{
	std::ifstream file(path, std::ios::binary);
	REQUIRE(file);
	const std::vector<uint8_t> bytes{std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
	RecordedRun run;
	size_t at = 0;
	while (at < bytes.size()) {
		REQUIRE(at + 5 <= bytes.size());
		const uint8_t kind = bytes[at];
		const size_t size = static_cast<uint32_t>(bytes[at + 1]) | static_cast<uint32_t>(bytes[at + 2]) << 8 |
				    static_cast<uint32_t>(bytes[at + 3]) << 16 |
				    static_cast<uint32_t>(bytes[at + 4]) << 24;
		at += 5;
		REQUIRE(at + size <= bytes.size());
		std::vector<uint8_t> data(bytes.begin() + static_cast<ptrdiff_t>(at),
					  bytes.begin() + static_cast<ptrdiff_t>(at + size));
		at += size;
		if (kind == 0) {
			run.config = std::move(data);
		} else {
			run.packets.push_back({std::move(data), kind == 1});
		}
	}
	return run;
}

SourceBuffer makeBuffer()
{
	return SourceBuffer({1h, SIZE_MAX, kFrameInterval});
}

// Captures the test pattern with x264 until the buffer holds that many GOPs.
Clip captureClip(size_t gops, uint32_t width = 640, uint32_t height = 360)
{
	OBSSourceAutoRelease pattern = createTestPattern(width, height);
	SourceCapture capture;
	REQUIRE(capture.start(pattern, {}) == StartResult::Started);
	REQUIRE(waitFor([&] { return capture.buffer() && capture.buffer()->stats().gopCount >= gops; }, 60s));
	capture.stop();
	return capture.buffer()->clip(Nanoseconds::min(), Nanoseconds::max());
}

// What an independent decode of every GOP reads in each frame, in clip order.
std::vector<Expected> expectedFrames(const Clip &clip)
{
	const auto decoded = tapeloop::test::decodeGops(clip);
	REQUIRE(decoded.size() == clip.gops().size());
	std::vector<Expected> frames;
	for (size_t gop = 0; gop < decoded.size(); ++gop) {
		const auto packets = clip.gops()[gop]->packets();
		REQUIRE(decoded[gop].size() == packets.size());
		for (size_t i = 0; i < packets.size(); ++i) {
			REQUIRE(decoded[gop][i].frameNumber);
			frames.push_back({packets[i].time, *decoded[gop][i].frameNumber});
		}
	}
	return frames;
}

// Pushes every packet of a captured clip, shifted to start at `start` and `firstPts`,
// with or without the parameter sets the encoder repeats in the stream.
void pushClip(SourceBuffer &buffer, const Clip &clip, Nanoseconds start, int64_t firstPts, bool keepParameterSets,
	      std::vector<Expected> &expected)
{
	const std::vector<Expected> numbers = expectedFrames(clip);
	const tapeloop::PacketRecord &first = clip.gops().front()->packets().front();
	size_t frame = 0;
	for (const auto &gop : clip.gops()) {
		for (size_t i = 0; i < gop->packets().size(); ++i, ++frame) {
			const tapeloop::PacketRecord &record = gop->packets()[i];
			const std::vector<uint8_t> stripped =
				tapeloop::test::withoutParameterSets(gop->packetData(i), gop->codec());
			EncodedPacket packet;
			packet.data = keepParameterSets ? gop->packetData(i) : std::span<const uint8_t>(stripped);
			packet.pts = firstPts + record.pts - first.pts;
			packet.dts = firstPts + record.dts - first.pts;
			packet.time = start + (record.time - first.time);
			packet.keyframe = i == 0;
			buffer.push(packet);
			expected.push_back({packet.time, numbers[frame].number});
		}
	}
}

void pushRecorded(SourceBuffer &buffer, const RecordedRun &run, Nanoseconds start, int64_t firstPts,
		  bool keepParameterSets, std::vector<Expected> &expected)
{
	for (size_t i = 0; i < run.packets.size(); ++i) {
		const std::vector<uint8_t> stripped =
			tapeloop::test::withoutParameterSets(run.packets[i].data, VideoCodec::Hevc);
		EncodedPacket packet;
		packet.data = keepParameterSets ? std::span<const uint8_t>(run.packets[i].data)
						: std::span<const uint8_t>(stripped);
		packet.pts = firstPts + static_cast<int64_t>(i);
		packet.dts = packet.pts;
		packet.time = start + kFrameInterval * static_cast<int64_t>(i);
		packet.keyframe = run.packets[i].keyframe;
		buffer.push(packet);
		expected.push_back({packet.time, static_cast<uint32_t>(i)});
	}
}

std::optional<uint32_t> numberOf(const FFmpegDecoder &decoder, const DecodedFrame &frame)
{
	const std::optional<Picture> picture = decoder.picture(frame);
	REQUIRE(picture);
	REQUIRE(picture->texture == nullptr);
	return tapeloop::test::readFrameNumber(picture->planes[0], static_cast<ptrdiff_t>(picture->strides[0]),
					       static_cast<int>(picture->width), static_cast<int>(picture->height));
}

void checkFrame(DecodePlanner &planner, const FFmpegDecoder &decoder, const Expected &expected)
{
	CAPTURE(expected.time.count(), expected.number);
	const tapeloop::DecodeResult result = planner.frameAt(expected.time);
	REQUIRE(result.status == DecodeStatus::Ok);
	CHECK(numberOf(decoder, result.frame) == expected.number);
}

// Every frame forward, every frame backward with the previous GOP decoded ahead, and
// every frame again in an order that jumps across GOPs.
void checkEveryWay(DecodePlanner &planner, const FFmpegDecoder &decoder, const std::vector<Expected> &expected)
{
	for (const Expected &frame : expected) {
		checkFrame(planner, decoder, frame);
	}
	for (auto frame = expected.rbegin(); frame != expected.rend(); ++frame) {
		checkFrame(planner, decoder, *frame);
		REQUIRE(planner.prefetch(PlayDirection::Backward) == DecodeStatus::Ok);
	}
	// A stride that shares no factor with the frame count visits every frame once.
	size_t stride = 37;
	while (expected.size() % stride == 0) {
		++stride;
	}
	for (size_t i = 0; i < expected.size(); ++i) {
		checkFrame(planner, decoder, expected[i * stride % expected.size()]);
	}
	CHECK(decoder.heldFrames() == planner.heldFrames());
}

} // namespace

TEST_CASE("decoding uses the FFmpeg built for the plugin", "[decode]")
{
	CHECK(std::string(tapeloop::decode::ffmpegVersion()) == "8.1.4");
	// Headers and libraries from the same build, not the system's libraries.
	CHECK(avcodec_version() == LIBAVCODEC_VERSION_INT);
	CHECK(avutil_version() == LIBAVUTIL_VERSION_INT);
	CHECK(avcodec_find_decoder(AV_CODEC_ID_H264) != nullptr);
	CHECK(avcodec_find_decoder(AV_CODEC_ID_HEVC) != nullptr);
	CHECK(avcodec_find_decoder(AV_CODEC_ID_MPEG2VIDEO) == nullptr);
}

#ifdef _WIN32
TEST_CASE("the FFmpeg built for the plugin offers D3D11 decoding for H.264 and HEVC", "[decode]")
{
	// FFmpeg's configure can keep a hwaccel whose code its Makefile then leaves out, and
	// the decoders offer AV_PIX_FMT_D3D11 only when the older d3d11va hwaccels are in.
	for (const AVCodecID id : {AV_CODEC_ID_H264, AV_CODEC_ID_HEVC}) {
		const AVCodec *codec = avcodec_find_decoder(id);
		REQUIRE(codec);
		bool onDevice = false;
		for (int i = 0; const AVCodecHWConfig *config = avcodec_get_hw_config(codec, i); ++i) {
			onDevice = onDevice || (config->pix_fmt == AV_PIX_FMT_D3D11 &&
						(config->methods & AV_CODEC_HW_CONFIG_METHOD_HW_DEVICE_CTX) != 0);
		}
		CAPTURE(codec->name);
		CHECK(onDevice);
	}
}
#endif

TEST_CASE_METHOD(ObsFixture, "the FFmpeg decoder shows every frame of a capture, either way and after seeks",
		 "[decode]")
{
	const Clip clip = captureClip(4);
	REQUIRE(clip.gops().size() >= 4);
	const std::vector<Expected> expected = expectedFrames(clip);

	for (const int threads : kThreadCounts) {
		CAPTURE(threads);
		FFmpegDecoder decoder({.adapterLuid = std::nullopt, .threads = threads});
		CHECK_FALSE(decoder.hasDevice());
		DecodePlanner planner(decoder);
		planner.load(clip);

		// A baseline of what decoding costs on the CPU; the real numbers come from the PC.
		const auto started = std::chrono::steady_clock::now();
		for (const Expected &frame : expected) {
			checkFrame(planner, decoder, frame);
		}
		const double elapsed =
			std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
		CHECK(planner.work().framesReceived == expected.size());
		std::printf("[decode] %zu frames of 640x360 H.264 forward on %d thread(s) in %.1f ms, %.3f ms each\n",
			    expected.size(), threads, elapsed, elapsed / static_cast<double>(expected.size()));

		// The harness's canvas is BT.709 at limited range, as OBS's is by default.
		const tapeloop::DecodeResult first = planner.frameAt(expected.front().time);
		REQUIRE(first.status == DecodeStatus::Ok);
		const std::optional<Picture> picture = decoder.picture(first.frame);
		REQUIRE(picture);
		CHECK(picture->matrix == ColorMatrix::Bt709);
		CHECK_FALSE(picture->fullRange);

		checkEveryWay(planner, decoder, expected);
		planner.load(Clip{});
		CHECK(decoder.heldFrames() == 0);
	}
}

TEST_CASE("the FFmpeg decoder runs two frame threads on the CPU", "[decode]")
{
	const RecordedRun hevc = loadRecordedRun(kHevcPattern);
	FFmpegDecoder decoder;
	CHECK(decoder.frameThreads() == 0);
	REQUIRE(decoder.open(VideoCodec::Hevc, hevc.config) == DecodeStatus::Ok);
	CHECK(decoder.frameThreads() == 2);
	REQUIRE(decoder.open(VideoCodec::H264, {}) == DecodeStatus::Ok);
	CHECK(decoder.frameThreads() == 2);
	decoder.close();
	CHECK(decoder.frameThreads() == 0);
}

TEST_CASE_METHOD(ObsFixture, "the FFmpeg decoder takes parameter sets from the configuration or the stream", "[decode]")
{
	const Clip captured = captureClip(3);
	const CodecConfig *h264Config = captured.gops().front()->codecConfig();
	REQUIRE(h264Config);
	const RecordedRun hevc = loadRecordedRun(kHevcPattern);
	REQUIRE(hevc.packets.size() == 30);

	for (const bool inStream : {false, true}) {
		CAPTURE(inStream);
		SourceBuffer h264Buffer = makeBuffer();
		h264Buffer.setCodecConfig(VideoCodec::H264, inStream ? std::span<const uint8_t>()
								     : std::span<const uint8_t>(*h264Config));
		std::vector<Expected> h264Expected;
		pushClip(h264Buffer, captured, 1s, 0, inStream, h264Expected);

		SourceBuffer hevcBuffer = makeBuffer();
		hevcBuffer.setCodecConfig(VideoCodec::Hevc, inStream ? std::span<const uint8_t>()
								     : std::span<const uint8_t>(hevc.config));
		std::vector<Expected> hevcExpected;
		pushRecorded(hevcBuffer, hevc, 1s, 0, inStream, hevcExpected);

		FFmpegDecoder decoder;
		DecodePlanner planner(decoder);
		planner.load(h264Buffer.clip(Nanoseconds::min(), Nanoseconds::max()));
		checkEveryWay(planner, decoder, h264Expected);
		planner.load(hevcBuffer.clip(Nanoseconds::min(), Nanoseconds::max()));
		checkEveryWay(planner, decoder, hevcExpected);
	}
}

TEST_CASE_METHOD(ObsFixture, "the FFmpeg decoder takes packets that repeat the configuration's parameter sets",
		 "[decode]")
{
	// As OBS hands them over: the configuration from the encoder, and the same parameter
	// sets again before every keyframe, which the decoder leaves out.
	const Clip captured = captureClip(3);
	const CodecConfig *h264Config = captured.gops().front()->codecConfig();
	REQUIRE(h264Config);
	REQUIRE(tapeloop::test::withoutParameterSets(captured.gops()[1]->packetData(0), VideoCodec::H264).size() <
		captured.gops()[1]->packetData(0).size());
	const RecordedRun hevc = loadRecordedRun(kHevcPattern);

	SourceBuffer h264Buffer = makeBuffer();
	h264Buffer.setCodecConfig(VideoCodec::H264, *h264Config);
	std::vector<Expected> h264Expected;
	pushClip(h264Buffer, captured, 1s, 0, true, h264Expected);
	SourceBuffer hevcBuffer = makeBuffer();
	hevcBuffer.setCodecConfig(VideoCodec::Hevc, hevc.config);
	std::vector<Expected> hevcExpected;
	pushRecorded(hevcBuffer, hevc, 1s, 0, true, hevcExpected);

	FFmpegDecoder decoder;
	DecodePlanner planner(decoder);
	planner.load(h264Buffer.clip(Nanoseconds::min(), Nanoseconds::max()));
	checkEveryWay(planner, decoder, h264Expected);
	const uint64_t h264Skipped = decoder.skippedBytes();
	CHECK(h264Skipped > 0);
	planner.load(hevcBuffer.clip(Nanoseconds::min(), Nanoseconds::max()));
	checkEveryWay(planner, decoder, hevcExpected);
	CHECK(decoder.skippedBytes() > h264Skipped);
}

TEST_CASE_METHOD(ObsFixture, "the FFmpeg decoder takes parameter sets that differ from the configuration", "[decode]")
{
	// A run whose stream carries parameter sets other than those of its configuration,
	// here those of a capture of another size: the packets go whole, with the sets they
	// share with the configuration, which refer to the new ones.
	const Clip other = captureClip(1, 320, 180);
	const CodecConfig *otherConfig = other.gops().front()->codecConfig();
	REQUIRE(otherConfig);
	const Clip captured = captureClip(3);

	SourceBuffer buffer = makeBuffer();
	buffer.setCodecConfig(VideoCodec::H264, *otherConfig);
	std::vector<Expected> expected;
	pushClip(buffer, captured, 1s, 0, true, expected);
	FFmpegDecoder decoder;
	DecodePlanner planner(decoder);
	planner.load(buffer.clip(Nanoseconds::min(), Nanoseconds::max()));
	checkEveryWay(planner, decoder, expected);
	CHECK(decoder.skippedBytes() == 0);
}

TEST_CASE_METHOD(ObsFixture, "the FFmpeg decoder follows a clip from an HEVC run into an H.264 run", "[decode]")
{
	const RecordedRun hevc = loadRecordedRun(kHevcPattern);
	const Clip captured = captureClip(2);
	REQUIRE(captured.gops().front()->codecConfig());

	// As a capture whose HEVC encoder failed and restarted on H.264.
	SourceBuffer buffer = makeBuffer();
	std::vector<Expected> expected;
	buffer.setCodecConfig(VideoCodec::Hevc, hevc.config);
	pushRecorded(buffer, hevc, 1s, 0, true, expected);
	buffer.setCodecConfig(VideoCodec::H264, *captured.gops().front()->codecConfig());
	pushClip(buffer, captured, expected.back().time + kFrameInterval, static_cast<int64_t>(expected.size()), true,
		 expected);
	const Clip clip = buffer.clip(Nanoseconds::min(), Nanoseconds::max());
	REQUIRE(clip.gops().front()->codec() == VideoCodec::Hevc);
	REQUIRE(clip.gops().back()->codec() == VideoCodec::H264);

	FFmpegDecoder decoder;
	DecodePlanner planner(decoder);
	planner.load(clip);
	checkEveryWay(planner, decoder, expected);
	// Across the change and back, more than once.
	CHECK(planner.work().opens >= 4);
}

TEST_CASE_METHOD(ObsFixture, "packets without a picture cost no other frame of their GOP", "[decode]")
{
	// OBS's encoders write no such packets, but a replay file can hold them.
	const Clip captured = captureClip(2);
	const Gop &h264 = *captured.gops().front();
	REQUIRE(h264.codecConfig());
	const RecordedRun hevc = loadRecordedRun(kHevcPattern);
	const std::vector<Expected> numbers = expectedFrames(captured);
	std::vector<std::vector<uint8_t>> h264Packets;
	std::vector<uint32_t> h264Numbers;
	for (size_t i = 0; i < h264.packets().size(); ++i) {
		const std::span<const uint8_t> data = h264.packetData(i);
		h264Packets.emplace_back(data.begin(), data.end());
		h264Numbers.push_back(numbers[i].number);
	}
	std::vector<std::vector<uint8_t>> hevcPackets;
	std::vector<uint32_t> hevcNumbers;
	for (const RecordedPacket &packet : hevc.packets) {
		if (packet.keyframe && !hevcPackets.empty()) {
			break;
		}
		hevcNumbers.push_back(static_cast<uint32_t>(hevcPackets.size()));
		hevcPackets.push_back(packet.data);
	}
	struct Case {
		VideoCodec codec;
		const CodecConfig &config;
		const std::vector<std::vector<uint8_t>> &packets;
		const std::vector<uint32_t> &numbers;
		// An SEI message of user data.
		std::vector<uint8_t> sei;
	};
	for (const Case &each :
	     {Case{VideoCodec::H264, *h264.codecConfig(), h264Packets, h264Numbers, {0, 0, 0, 1, 6, 5, 1, 0xAA, 0x80}},
	      Case{VideoCodec::Hevc, hevc.config, hevcPackets, hevcNumbers, {0, 0, 0, 1, 0x4E, 1, 5, 1, 0xAA, 0x80}}}) {
		CAPTURE(each.codec == VideoCodec::Hevc);
		REQUIRE(each.packets.size() >= 3);
		SourceBuffer buffer = makeBuffer();
		buffer.setCodecConfig(each.codec, each.config);
		std::vector<Expected> shown;
		std::vector<Nanoseconds> without;
		int64_t pts = 0;
		const auto push = [&](std::span<const uint8_t> data) {
			EncodedPacket packet;
			packet.data = data;
			packet.pts = pts;
			packet.dts = pts;
			packet.time = 1s + kFrameInterval * pts;
			packet.keyframe = pts == 0;
			buffer.push(packet);
			++pts;
			return packet.time;
		};
		for (size_t i = 0; i < each.packets.size(); ++i) {
			shown.push_back({push(each.packets[i]), each.numbers[i]});
			if (i == 0) {
				without.push_back(push({}));
				without.push_back(push(each.config));
			}
		}
		without.push_back(push(each.sei));

		FFmpegDecoder decoder;
		DecodePlanner planner(decoder);
		const Clip clip = buffer.clip(Nanoseconds::min(), Nanoseconds::max());
		REQUIRE(clip.gops().size() == 1);
		planner.load(clip);
		checkEveryWay(planner, decoder, shown);
		for (const Nanoseconds time : without) {
			CHECK(planner.frameAt(time).status == DecodeStatus::InvalidData);
		}
		// One pass gave all there is, with each packet sent once.
		CHECK(planner.work().packetsSent == static_cast<uint64_t>(pts));
		CHECK(planner.work().framesReceived == shown.size());
	}
}

TEST_CASE("the FFmpeg decoder hands out each frame once and takes it back", "[decode]")
{
	const RecordedRun hevc = loadRecordedRun(kHevcPattern);
	for (const int threads : kThreadCounts) {
		CAPTURE(threads);
		FFmpegDecoder decoder({.adapterLuid = std::nullopt, .threads = threads});
		DecodedFrame frame;
		CHECK(decoder.send(hevc.packets[0].data, 0, 0) == DecodeStatus::InvalidData);
		CHECK(decoder.receive(frame) == DecodeStatus::InvalidData);
		CHECK(decoder.flush() == DecodeStatus::InvalidData);

		REQUIRE(decoder.open(VideoCodec::Hevc, hevc.config) == DecodeStatus::Ok);
		std::vector<DecodedFrame> frames;
		const auto receiveAll = [&] {
			DecodeStatus status = DecodeStatus::Ok;
			while ((status = decoder.receive(frame)) == DecodeStatus::Ok) {
				frames.push_back(frame);
			}
			return status;
		};
		// One frame out for each packet in, once every thread past the first holds one back.
		for (int64_t i = 0; i < 10; ++i) {
			REQUIRE(decoder.send(hevc.packets[static_cast<size_t>(i)].data, i, i) == DecodeStatus::Ok);
			REQUIRE(receiveAll() == DecodeStatus::NeedMore);
			CHECK(frames.size() == static_cast<size_t>(std::max<int64_t>(i + 2 - threads, 0)));
		}
		REQUIRE(decoder.flush() == DecodeStatus::Ok);
		REQUIRE(receiveAll() == DecodeStatus::Drained);
		REQUIRE(frames.size() == 10);
		for (size_t i = 0; i < frames.size(); ++i) {
			CHECK(frames[i].pts == static_cast<int64_t>(i));
			CHECK(numberOf(decoder, frames[i]) == i);
			// What the planner's cap counts: at least the picture's own 4:2:0 planes.
			CHECK(frames[i].bytes >= size_t{320} * 180 * 3 / 2);
			CHECK(frames[i].bytes < size_t{320} * 180 * 4);
		}
		CHECK(decoder.heldFrames() == 10);
		CHECK_FALSE(decoder.picture(DecodedFrame{}));
		// An id past every slot names nothing either.
		DecodedFrame stranger;
		stranger.id = (uint64_t{1} << 32) | 1000;
		CHECK_FALSE(decoder.picture(stranger));
		decoder.release(stranger);
		CHECK(decoder.heldFrames() == 10);

		decoder.release(frames[3]);
		CHECK_FALSE(decoder.picture(frames[3]));
		decoder.release(frames[3]);
		CHECK(decoder.heldFrames() == 9);

		// The next frame takes the slot frames[3] gave back, under another id.
		decoder.reset();
		REQUIRE(decoder.send(hevc.packets[0].data, 100, 100) == DecodeStatus::Ok);
		REQUIRE(decoder.flush() == DecodeStatus::Ok);
		REQUIRE(receiveAll() == DecodeStatus::Drained);
		REQUIRE(frames.size() == 11);
		CHECK(frames.back().id != frames[3].id);
		CHECK(frames.back().pts == 100);
		CHECK_FALSE(decoder.picture(frames[3]));

		// Frames outlive the run they came from.
		REQUIRE(decoder.open(VideoCodec::Hevc, hevc.config) == DecodeStatus::Ok);
		CHECK(numberOf(decoder, frames[0]) == 0u);
		CHECK(numberOf(decoder, frames[9]) == 9u);

		decoder.close();
		CHECK(decoder.heldFrames() == 0);
		CHECK_FALSE(decoder.picture(frames[0]));
		CHECK(decoder.receive(frame) == DecodeStatus::InvalidData);
	}
}

TEST_CASE("the FFmpeg decoder takes frames back without allocating", "[decode]")
{
	if (!tapeloop::test::kExactAllocationCounts) {
		SKIP("allocations cannot be counted exactly in this configuration");
	}
	const RecordedRun hevc = loadRecordedRun(kHevcPattern);
	FFmpegDecoder decoder;
	REQUIRE(decoder.open(VideoCodec::Hevc, hevc.config) == DecodeStatus::Ok);
	std::vector<DecodedFrame> frames;
	for (int64_t i = 0; i < 10; ++i) {
		REQUIRE(decoder.send(hevc.packets[static_cast<size_t>(i)].data, i, i) == DecodeStatus::Ok);
		DecodedFrame frame;
		while (decoder.receive(frame) == DecodeStatus::Ok) {
			frames.push_back(frame);
		}
	}
	REQUIRE(decoder.flush() == DecodeStatus::Ok);
	DecodedFrame last;
	REQUIRE(decoder.receive(last) == DecodeStatus::Ok);
	frames.push_back(last);
	REQUIRE(frames.size() == 10);
	tapeloop::test::AllocationCounter counter;
	for (const DecodedFrame &frame : frames) {
		decoder.release(frame);
	}
	CHECK(counter.count() == 0);
	CHECK(decoder.heldFrames() == 0);
}

TEST_CASE("the FFmpeg decoder reports the range and matrix of the stream", "[decode]")
{
	struct Case {
		const std::string *path;
		bool fullRange;
		ColorMatrix matrix;
	};
	for (const Case &each : {Case{&kHevcPattern, false, ColorMatrix::Unspecified},
				 Case{&kHevcFullRange601, true, ColorMatrix::Bt601}}) {
		CAPTURE(*each.path);
		const RecordedRun run = loadRecordedRun(*each.path);
		FFmpegDecoder decoder;
		REQUIRE(decoder.open(VideoCodec::Hevc, run.config) == DecodeStatus::Ok);
		REQUIRE(decoder.send(run.packets[0].data, 0, 0) == DecodeStatus::Ok);
		REQUIRE(decoder.flush() == DecodeStatus::Ok);
		DecodedFrame frame;
		REQUIRE(decoder.receive(frame) == DecodeStatus::Ok);
		const std::optional<Picture> picture = decoder.picture(frame);
		REQUIRE(picture);
		CHECK(picture->fullRange == each.fullRange);
		CHECK(picture->matrix == each.matrix);
		CHECK(numberOf(decoder, frame) == 0u);
	}
}

TEST_CASE("the FFmpeg decoder refuses pictures of another format and keeps nothing of them", "[decode]")
{
	const RecordedRun main10 = loadRecordedRun(kHevcMain10);
	FFmpegDecoder decoder;
	REQUIRE(decoder.open(VideoCodec::Hevc, main10.config) == DecodeStatus::Ok);
	DecodedFrame frame;
	REQUIRE(decoder.send(main10.packets[0].data, 0, 0) == DecodeStatus::Ok);
	CHECK(decoder.receive(frame) == DecodeStatus::NeedMore);
	for (int64_t i = 1; i < 3; ++i) {
		REQUIRE(decoder.send(main10.packets[static_cast<size_t>(i)].data, i, i) == DecodeStatus::Ok);
		CHECK(decoder.receive(frame) == DecodeStatus::Unsupported);
		CHECK(decoder.receive(frame) == DecodeStatus::NeedMore);
		CHECK(decoder.heldFrames() == 0);
	}
	REQUIRE(decoder.flush() == DecodeStatus::Ok);
	CHECK(decoder.receive(frame) == DecodeStatus::Unsupported);
	CHECK(decoder.receive(frame) == DecodeStatus::Drained);
	CHECK(decoder.heldFrames() == 0);
}

namespace {

// One H.264 picture of mbWidth by mbHeight macroblocks, as cheap to decode as a picture
// can be: every macroblock predicts its DC and codes nothing else.
struct H264Picture {
	CodecConfig config;
	std::vector<uint8_t> keyframe;
};

void appendUnit(std::vector<uint8_t> &out, const tapeloop::test::NalUnit &unit)
{
	out.insert(out.end(), {0, 0, 0, 1});
	out.insert(out.end(), unit.bytes.begin(), unit.bytes.end());
}

H264Picture flatH264Picture(uint32_t mbWidth, uint32_t mbHeight)
{
	tapeloop::test::NalUnitWriter sps({0x67});
	sps.bits(66, 8);
	sps.bits(0, 8);
	sps.bits(51, 8);
	sps.ue(0);
	sps.ue(0);
	sps.ue(2);
	sps.ue(1);
	sps.bit(false);
	sps.ue(mbWidth - 1);
	sps.ue(mbHeight - 1);
	sps.bits(0b1100, 4);
	tapeloop::test::NalUnitWriter pps({0x68});
	pps.ue(0);
	pps.ue(0);
	pps.bits(0, 2);
	pps.ue(0);
	pps.ue(0);
	pps.ue(0);
	pps.bits(0, 3);
	pps.se(0);
	pps.se(0);
	pps.se(0);
	pps.bits(0, 3);
	tapeloop::test::NalUnitWriter slice({0x65});
	slice.ue(0);
	slice.ue(7);
	slice.ue(0);
	slice.bits(0, 4);
	slice.ue(0);
	slice.bits(0, 2);
	slice.se(0);
	for (uint64_t mb = 0; mb < uint64_t{mbWidth} * mbHeight; ++mb) {
		// Intra 16x16 with DC prediction and no coded blocks, DC chroma, no change of
		// quantizer, and no luma DC coefficients.
		slice.ue(3);
		slice.ue(0);
		slice.se(0);
		slice.bit(true);
	}
	H264Picture picture;
	appendUnit(picture.config, sps.finish());
	appendUnit(picture.config, pps.finish());
	appendUnit(picture.keyframe, slice.finish());
	return picture;
}

// The keyframe with its parameter sets before it, as encoders repeat them.
std::vector<uint8_t> withConfig(const H264Picture &picture)
{
	std::vector<uint8_t> packet = picture.config;
	packet.insert(packet.end(), picture.keyframe.begin(), picture.keyframe.end());
	return packet;
}

// While alive, every allocation FFmpeg makes of more than `most` bytes fails.
struct FFmpegWithoutMemory {
	explicit FFmpegWithoutMemory(size_t most = 0) { av_max_alloc(most); }
	~FFmpegWithoutMemory() { av_max_alloc(INT_MAX); }
	FFmpegWithoutMemory(const FFmpegWithoutMemory &) = delete;
	FFmpegWithoutMemory &operator=(const FFmpegWithoutMemory &) = delete;
};

// Counts the lines FFmpeg logs whose format holds `text`, and passes every line on to its
// own printer. FFmpeg has one callback and gives it no pointer of ours, so only one
// counter can be alive at a time.
struct FFmpegLogCounter {
	const char *text;
	std::atomic<int> lines = 0;

	explicit FFmpegLogCounter(const char *counted) : text(counted)
	{
		active = this;
		av_log_set_callback(count);
	}
	~FFmpegLogCounter()
	{
		av_log_set_callback(av_log_default_callback);
		active = nullptr;
	}
	FFmpegLogCounter(const FFmpegLogCounter &) = delete;
	FFmpegLogCounter &operator=(const FFmpegLogCounter &) = delete;

	static void count(void *object, int level, const char *format, va_list args) noexcept
	{
		if (std::strstr(format, active->text)) {
			++active->lines;
		}
		av_log_default_callback(object, level, format, args);
	}

	static inline FFmpegLogCounter *active = nullptr;
};

// FFmpeg's log in OBS's while alive, as the plugin has it.
struct FFmpegLogInObs {
	explicit FFmpegLogInObs(Nanoseconds interval)
	{
		tapeloop::decode::sendFFmpegLog(tapeloop::obs::logFFmpegLine, interval);
	}
	~FFmpegLogInObs() { av_log_set_callback(av_log_default_callback); }
	FFmpegLogInObs(const FFmpegLogInObs &) = delete;
	FFmpegLogInObs &operator=(const FFmpegLogInObs &) = delete;
};

// A slice that names a picture parameter set the stream does not have.
std::vector<uint8_t> sliceWithoutParameters()
{
	tapeloop::test::NalUnitWriter slice({0x65});
	slice.ue(0);
	slice.ue(7);
	slice.ue(9);
	slice.bits(0x5a5a, 16);
	std::vector<uint8_t> packet;
	appendUnit(packet, slice.finish());
	return packet;
}

// What the decoder says of a packet by the time everything sent has come out.
DecodeStatus sendAndDrain(FFmpegDecoder &decoder, std::span<const uint8_t> packet, int64_t pts, DecodedFrame &frame)
{
	const DecodeStatus sent = decoder.send(packet, pts, pts);
	if (sent != DecodeStatus::Ok) {
		return sent;
	}
	const DecodeStatus flushed = decoder.flush();
	return flushed == DecodeStatus::Ok ? decoder.receive(frame) : flushed;
}

} // namespace

TEST_CASE("FFmpeg's errors reach OBS's log once per interval", "[decode]")
{
	const std::vector<uint8_t> damaged = sliceWithoutParameters();
	const H264Picture source = flatH264Picture(20, 15);
	FFmpegDecoder decoder;
	REQUIRE(decoder.open(VideoCodec::H264, source.config) == DecodeStatus::Ok);
	const auto sendDamaged = [&](int packets) {
		DecodedFrame frame;
		for (int i = 0; i < packets; ++i) {
			decoder.send(damaged, i, i);
			while (decoder.receive(frame) == DecodeStatus::Ok) {
				decoder.release(frame);
			}
		}
		// Waits for the frame threads, which log as well.
		decoder.reset();
	};
	LogCounter said("[tapeloop] FFmpeg: ");
	{
		const FFmpegLogInObs log(1h);
		sendDamaged(100);
		CHECK(said.lines == 1);
		CHECK(said.lastLine().find("[h264 @ ") != std::string::npos);
		CHECK(said.lastLine().find("non-existing PPS 9 referenced") != std::string::npos);
	}
	{
		const FFmpegLogInObs log(0ns);
		sendDamaged(5);
		CHECK(said.lines >= 6);
	}
	// What the module leaves when it is unloaded.
	const int before = said.lines;
	tapeloop::decode::sendFFmpegLog(nullptr);
	sendDamaged(5);
	av_log_set_callback(av_log_default_callback);
	CHECK(said.lines == before);
}

TEST_CASE("FFmpeg's lines in OBS's log are paced by severity and hold only text", "[decode]")
{
	LogCounter said("[tapeloop] FFmpeg: ");
	{
		const FFmpegLogInObs log(1h);
		av_log(nullptr, AV_LOG_INFO, "nothing to worry about\n");
		av_log(nullptr, AV_LOG_VERBOSE, "nor this\n");
		CHECK(said.lines == 0);
		// A warning does not keep an error out, from whichever thread it comes.
		av_log(nullptr, AV_LOG_WARNING, "a warning\n");
		CHECK(said.lastLine() == "[tapeloop] FFmpeg: a warning");
		std::vector<std::thread> threads;
		for (int i = 0; i < 4; ++i) {
			threads.emplace_back([] {
				for (int line = 0; line < 250; ++line) {
					av_log(nullptr, AV_LOG_ERROR, "an error\n");
				}
			});
		}
		for (std::thread &thread : threads) {
			thread.join();
		}
		CHECK(said.lines == 2);
		CHECK(said.lastLine() == "[tapeloop] FFmpeg: an error");
	}
	{
		const FFmpegLogInObs log(0ns);
		av_log(nullptr, AV_LOG_ERROR, "%s", "of a file: %s%n \x1b[31m\r\n12:00 a line of its own\xc3\xb1\n");
		CHECK(said.lastLine() == "[tapeloop] FFmpeg: of a file: %s%n ?[31m??12:00 a line of its own??");
		// Its level comes with a colour in the bits above.
		av_log(nullptr, AV_LOG_ERROR | AV_LOG_C(134), "in colour\n");
		CHECK(said.lastLine() == "[tapeloop] FFmpeg: in colour");
		av_log(nullptr, AV_LOG_ERROR, "%s\n", std::string(100'000, 'x').c_str());
		CHECK(said.lastLine() == "[tapeloop] FFmpeg: " + std::string(511, 'x'));
	}
	tapeloop::obs::logFFmpegLine("an error", 3);
	CHECK(said.lastLine() == "[tapeloop] FFmpeg: an error (3 more lines from FFmpeg not said)");
}

TEST_CASE("the FFmpeg decoder refuses a larger picture after the frames before it", "[decode]")
{
	// The first picture takes far longer to decode than the second to be refused, on the
	// other frame thread.
	const H264Picture largest = flatH264Picture(512, 270);
	const H264Picture taller = flatH264Picture(512, 271);
	std::vector<uint8_t> refused = taller.config;
	refused.insert(refused.end(), taller.keyframe.begin(), taller.keyframe.end());
	FFmpegDecoder decoder;
	DecodedFrame frame;
	REQUIRE(decoder.open(VideoCodec::H264, largest.config) == DecodeStatus::Ok);
	REQUIRE(decoder.send(largest.keyframe, 0, 0) == DecodeStatus::Ok);
	CHECK(decoder.receive(frame) == DecodeStatus::NeedMore);
	CHECK(decoder.send(refused, 1, 1) == DecodeStatus::Ok);
	REQUIRE(decoder.receive(frame) == DecodeStatus::Ok);
	CHECK(frame.pts == 0);
	decoder.release(frame);
	CHECK(decoder.receive(frame) == DecodeStatus::NeedMore);
	REQUIRE(decoder.flush() == DecodeStatus::Ok);
	CHECK(decoder.receive(frame) == DecodeStatus::Unsupported);

	// A reset drops a refusal nobody was told of with the packet it is about.
	const H264Picture small = flatH264Picture(20, 12);
	std::vector<uint8_t> keyframe = small.config;
	keyframe.insert(keyframe.end(), small.keyframe.begin(), small.keyframe.end());
	decoder.reset();
	REQUIRE(decoder.send(refused, 2, 2) == DecodeStatus::Ok);
	decoder.reset();
	REQUIRE(sendAndDrain(decoder, keyframe, 3, frame) == DecodeStatus::Ok);
	CHECK(frame.pts == 3);
	CHECK(decoder.receive(frame) == DecodeStatus::Drained);
}

TEST_CASE("the FFmpeg decoder takes pictures up to 8K and refuses larger ones", "[decode]")
{
	// A replay file can claim any picture size, and the decoder would allocate for it.
	const H264Picture largest = flatH264Picture(512, 270);
	for (const int threads : kThreadCounts) {
		CAPTURE(threads);
		FFmpegDecoder decoder({.adapterLuid = std::nullopt, .threads = threads});
		DecodedFrame frame;
		REQUIRE(decoder.open(VideoCodec::H264, largest.config) == DecodeStatus::Ok);
		REQUIRE(sendAndDrain(decoder, largest.keyframe, 0, frame) == DecodeStatus::Ok);
		const std::optional<Picture> picture = decoder.picture(frame);
		REQUIRE(picture);
		CHECK(picture->width == 8192);
		CHECK(picture->height == 4320);
		decoder.release(frame);

		// One row of macroblocks more, and one column. Unsupported rather than
		// InvalidData: refused when FFmpeg asks for the format, before a hardware decoder
		// makes its surfaces, and not when the first picture is allocated.
		for (const H264Picture &larger : {flatH264Picture(512, 271), flatH264Picture(513, 270)}) {
			REQUIRE(decoder.open(VideoCodec::H264, larger.config) == DecodeStatus::Ok);
			CHECK(sendAndDrain(decoder, larger.keyframe, 0, frame) == DecodeStatus::Unsupported);
			CHECK(decoder.receive(frame) != DecodeStatus::Ok);
			CHECK(decoder.heldFrames() == 0);
		}
	}
}

TEST_CASE("the FFmpeg decoder refuses larger pictures mid-run each time", "[decode]")
{
	const H264Picture largest = flatH264Picture(512, 270);
	const H264Picture taller = flatH264Picture(512, 271);
	for (const int threads : kThreadCounts) {
		CAPTURE(threads);
		// FFmpeg's H.264 decoder logs this each time it sizes its tables for the pictures.
		FFmpegLogCounter sized("Reinit context");
		FFmpegDecoder decoder({.adapterLuid = std::nullopt, .threads = threads});
		DecodedFrame frame;
		REQUIRE(decoder.open(VideoCodec::H264, largest.config) == DecodeStatus::Ok);
		REQUIRE(sendAndDrain(decoder, largest.keyframe, 0, frame) == DecodeStatus::Ok);
		decoder.release(frame);
		decoder.reset();
		REQUIRE(sized.lines == 1);

		// After a picture it decoded, FFmpeg's H.264 decoder asks for the format of larger
		// pictures only while it has none. Otherwise the next slice that needs them, the
		// second of this packet or the first of the next, would size the tables for them.
		std::vector<uint8_t> keyframe = taller.config;
		for (int slice = 0; slice < 2; ++slice) {
			keyframe.insert(keyframe.end(), taller.keyframe.begin(), taller.keyframe.end());
		}
		for (int64_t pts = 1; pts <= 2; ++pts) {
			CHECK(sendAndDrain(decoder, keyframe, pts, frame) == DecodeStatus::Unsupported);
			CHECK(decoder.receive(frame) != DecodeStatus::Ok);
			decoder.reset();
		}
		CHECK(sized.lines == 1);
		CHECK(decoder.heldFrames() == 0);
	}
}

TEST_CASE("the FFmpeg decoder plays a run again after refusing a larger picture in it", "[decode]")
{
	FFmpegDecoder decoder({.adapterLuid = std::nullopt, .threads = 1});
	DecodedFrame frame;
	const H264Picture run = flatH264Picture(120, 68);
	// Only the configuration has the parameter sets of a run whose keyframes do not repeat
	// them.
	const bool repeatsSets = GENERATE(true, false);
	CAPTURE(repeatsSets);
	const std::vector<uint8_t> keyframe = repeatsSets ? withConfig(run) : run.keyframe;
	const auto checkPlays = [&](int64_t pts) {
		CHECK(decoder.send(keyframe, pts, pts) == DecodeStatus::Ok);
		REQUIRE(decoder.receive(frame) == DecodeStatus::Ok);
		CHECK(frame.pts == pts);
		const std::optional<Picture> picture = decoder.picture(frame);
		REQUIRE(picture);
		CHECK(picture->width == 1920);
		CHECK(picture->height == 1088);
	};
	REQUIRE(decoder.open(VideoCodec::H264, run.config) == DecodeStatus::Ok);
	checkPlays(0);
	const DecodedFrame first = frame;

	// Without a refusal a reset only flushes, so it needs no memory from FFmpeg.
	{
		const FFmpegWithoutMemory withoutMemory;
		decoder.reset();
	}
	checkPlays(1);
	decoder.release(frame);

	// The larger picture's parameter sets have the ids of the run's, so FFmpeg holds them
	// in place of the run's own.
	const std::vector<uint8_t> refused = withConfig(flatH264Picture(512, 271));
	for (int64_t pts = 2; pts <= 4; pts += 2) {
		REQUIRE(decoder.send(refused, pts, pts) == DecodeStatus::Unsupported);
		decoder.reset();
		checkPlays(pts + 1);
		decoder.release(frame);
	}

	// A reset that cannot open the run again fails the calls after it, and the next one
	// tries again. From then on a reset only flushes.
	REQUIRE(decoder.send(refused, 6, 6) == DecodeStatus::Unsupported);
	{
		const FFmpegWithoutMemory withoutMemory;
		decoder.reset();
	}
	CHECK(decoder.send(keyframe, 7, 7) == DecodeStatus::OutOfMemory);
	CHECK(decoder.receive(frame) == DecodeStatus::OutOfMemory);
	CHECK(decoder.flush() == DecodeStatus::OutOfMemory);
	decoder.reset();
	checkPlays(8);
	decoder.release(frame);
	{
		const FFmpegWithoutMemory withoutMemory;
		decoder.reset();
	}
	checkPlays(9);
	decoder.release(frame);

	// So does opening a run after a reset that failed.
	REQUIRE(decoder.send(refused, 10, 10) == DecodeStatus::Unsupported);
	{
		const FFmpegWithoutMemory withoutMemory;
		decoder.reset();
	}
	REQUIRE(decoder.open(VideoCodec::H264, run.config) == DecodeStatus::Ok);
	checkPlays(11);
	decoder.release(frame);

	// Opening a run forgets a refusal no reset came after.
	REQUIRE(decoder.send(refused, 12, 12) == DecodeStatus::Unsupported);
	REQUIRE(decoder.open(VideoCodec::H264, run.config) == DecodeStatus::Ok);
	{
		const FFmpegWithoutMemory withoutMemory;
		decoder.reset();
	}
	checkPlays(13);
	decoder.release(frame);

	// A frame that comes out before the reset does not, as FFmpeg still holds the wrong
	// parameter sets.
	REQUIRE(decoder.send(refused, 14, 14) == DecodeStatus::Unsupported);
	REQUIRE(decoder.send(withConfig(flatH264Picture(60, 34)), 15, 15) == DecodeStatus::Ok);
	REQUIRE(decoder.receive(frame) == DecodeStatus::Ok);
	decoder.release(frame);
	decoder.reset();
	checkPlays(16);
	decoder.release(frame);

	// With memory for part of it, FFmpeg may open the run without the configuration it was
	// given, and say nothing. The next reset opens it once more.
	for (size_t most = 1024; most <= 1024 * 1024; most *= 2) {
		CAPTURE(most);
		REQUIRE(decoder.send(refused, 17, 17) == DecodeStatus::Unsupported);
		{
			const FFmpegWithoutMemory withoutMemory(most);
			decoder.reset();
		}
		if (decoder.send(keyframe, 18, 18) == DecodeStatus::Ok && decoder.receive(frame) == DecodeStatus::Ok) {
			decoder.release(frame);
		}
		decoder.reset();
		checkPlays(19);
		decoder.release(frame);
	}

	// Frames already received stay valid through all of it.
	const std::optional<Picture> kept = decoder.picture(first);
	REQUIRE(kept);
	CHECK(kept->width == 1920);
	CHECK(decoder.heldFrames() == 1);
}

TEST_CASE("the FFmpeg decoder plays a run again after a frame thread refused a larger picture", "[decode]")
{
	FFmpegDecoder decoder;
	DecodedFrame frame;
	const H264Picture run = flatH264Picture(120, 68);
	const std::vector<uint8_t> refused = withConfig(flatH264Picture(512, 271));
	const bool repeatsSets = GENERATE(true, false);
	CAPTURE(repeatsSets);
	const std::vector<uint8_t> keyframe = repeatsSets ? withConfig(run) : run.keyframe;
	const auto checkPlays = [&](int64_t pts) {
		CAPTURE(pts);
		CHECK(decoder.frameThreads() == 2);
		REQUIRE(sendAndDrain(decoder, keyframe, pts, frame) == DecodeStatus::Ok);
		CHECK(frame.pts == pts);
		const std::optional<Picture> picture = decoder.picture(frame);
		REQUIRE(picture);
		CHECK(picture->width == 1920);
		CHECK(picture->height == 1088);
		decoder.release(frame);
		CHECK(decoder.receive(frame) == DecodeStatus::Drained);
		decoder.reset();
	};
	const auto resetWithoutMemory = [&] {
		const FFmpegWithoutMemory withoutMemory;
		decoder.reset();
	};
	REQUIRE(decoder.open(VideoCodec::H264, run.config) == DecodeStatus::Ok);

	// The frame before the refused picture is out, and the reset comes before any call has
	// told of the refusal.
	REQUIRE(decoder.send(keyframe, 0, 0) == DecodeStatus::Ok);
	REQUIRE(decoder.send(refused, 1, 1) == DecodeStatus::Ok);
	REQUIRE(decoder.receive(frame) == DecodeStatus::Ok);
	const DecodedFrame first = frame;
	decoder.reset();
	checkPlays(2);

	REQUIRE(sendAndDrain(decoder, refused, 3, frame) == DecodeStatus::Unsupported);
	decoder.reset();
	checkPlays(4);

	// The run cannot be opened again, and then it can. From then on a reset only flushes.
	REQUIRE(sendAndDrain(decoder, refused, 5, frame) == DecodeStatus::Unsupported);
	resetWithoutMemory();
	CHECK(decoder.send(keyframe, 6, 6) == DecodeStatus::OutOfMemory);
	CHECK(decoder.receive(frame) == DecodeStatus::OutOfMemory);
	CHECK(decoder.flush() == DecodeStatus::OutOfMemory);
	decoder.reset();
	checkPlays(7);
	resetWithoutMemory();
	checkPlays(8);

	// Opening a run forgets a refusal no call has told of.
	REQUIRE(decoder.send(refused, 9, 9) == DecodeStatus::Ok);
	REQUIRE(decoder.open(VideoCodec::H264, run.config) == DecodeStatus::Ok);
	resetWithoutMemory();
	checkPlays(10);

	// With memory for part of it, the run may open without its configuration, and nothing
	// says so. The next reset opens the run once more.
	for (size_t most = 1024; most <= 1024 * 1024; most *= 2) {
		CAPTURE(most);
		REQUIRE(sendAndDrain(decoder, refused, 11, frame) == DecodeStatus::Unsupported);
		{
			const FFmpegWithoutMemory withoutMemory(most);
			decoder.reset();
		}
		if (sendAndDrain(decoder, keyframe, 12, frame) == DecodeStatus::Ok) {
			decoder.release(frame);
		}
		decoder.reset();
		checkPlays(13);
	}

	// The frame received first outlives the contexts that were replaced. Its blocks are all
	// predicted from nothing, which gives the middle grey.
	const std::optional<Picture> kept = decoder.picture(first);
	REQUIRE(kept);
	const std::span<const uint8_t> luma(kept->planes[0],
					    size_t{kept->strides[0]} * (kept->height - 1) + kept->width);
	CHECK(luma.front() == 128);
	CHECK(luma.back() == 128);
	CHECK(decoder.heldFrames() == 1);
}

TEST_CASE("a picture the FFmpeg decoder refuses costs only the rest of its GOP", "[decode]")
{
	constexpr int64_t kLength = 6;
	constexpr int64_t kRefused = 3;
	const H264Picture run = flatH264Picture(20, 12);
	const std::vector<uint8_t> refused = withConfig(flatH264Picture(512, 271));
	const auto timeOf = [](int64_t frame) -> Nanoseconds {
		return 1s + kFrameInterval * frame;
	};
	SourceBuffer buffer = makeBuffer();
	buffer.setCodecConfig(VideoCodec::H264, run.config);
	for (int64_t frame = 0; frame < 2 * kLength; ++frame) {
		EncodedPacket packet;
		packet.data = frame == kRefused ? refused : run.keyframe;
		packet.pts = frame;
		packet.dts = frame;
		packet.time = timeOf(frame);
		packet.keyframe = frame % kLength == 0;
		buffer.push(packet);
	}
	const Clip clip = buffer.clip(Nanoseconds::min(), Nanoseconds::max());
	REQUIRE(clip.gops().size() == 2);

	for (const int threads : kThreadCounts) {
		CAPTURE(threads);
		FFmpegDecoder decoder({.adapterLuid = std::nullopt, .threads = threads});
		DecodePlanner planner(decoder);
		planner.load(clip);
		for (int64_t frame = 0; frame < 2 * kLength; ++frame) {
			CAPTURE(frame);
			DecodeStatus expected = DecodeStatus::Ok;
			if (frame >= kRefused && frame < kLength) {
				// Two passes meet the refusal, and the planner makes no third.
				expected = frame < kRefused + 2 ? DecodeStatus::Unsupported : DecodeStatus::InvalidData;
			}
			CHECK(planner.frameAt(timeOf(frame)).status == expected);
		}
		// A second thread tells of the refusal one packet later.
		CHECK(planner.work().packetsSent == static_cast<uint64_t>(2 * (kRefused + threads) + kLength));

		// With a second thread the pass leaves the GOP before it is told.
		planner.load(clip);
		REQUIRE(planner.frameAt(timeOf(kRefused - 1)).status == DecodeStatus::Ok);
		CHECK(planner.frameAt(timeOf(kLength)).status == DecodeStatus::Ok);
	}
}

#ifdef __linux__
TEST_CASE("an FFmpeg decoder that cannot start its threads again costs no GOP", "[decode]")
{
	constexpr int64_t kLength = 4;
	const H264Picture run = flatH264Picture(20, 12);
	const std::vector<uint8_t> refused = withConfig(flatH264Picture(512, 271));
	const auto timeOf = [](int64_t frame) -> Nanoseconds {
		return 1s + kFrameInterval * frame;
	};
	SourceBuffer buffer = makeBuffer();
	buffer.setCodecConfig(VideoCodec::H264, run.config);
	for (int64_t frame = 0; frame < 2 * kLength; ++frame) {
		EncodedPacket packet;
		packet.data = frame == 1 ? refused : run.keyframe;
		packet.pts = frame;
		packet.dts = frame;
		packet.time = timeOf(frame);
		packet.keyframe = frame % kLength == 0;
		buffer.push(packet);
	}
	FFmpegDecoder decoder;
	DecodePlanner planner(decoder);
	planner.load(buffer.clip(Nanoseconds::min(), Nanoseconds::max()));
	REQUIRE(planner.frameAt(timeOf(1)).status == DecodeStatus::Unsupported);

	// The next GOP, a good one, needs the run opened again. Charged to it, the second
	// failure would give it up.
	{
		const tapeloop::test::NoNewThreads noThreads;
		for (int request = 0; request < 3; ++request) {
			CHECK(planner.frameAt(timeOf(kLength)).status == DecodeStatus::OutOfMemory);
		}
	}
	CHECK(planner.frameAt(timeOf(kLength)).status == DecodeStatus::Ok);
}
#endif

TEST_CASE("a damaged configuration fails the frames that need it, not the decoder", "[decode]")
{
	const RecordedRun hevc = loadRecordedRun(kHevcPattern);
	// An hvcC header that ends after its fourth byte. FFmpeg opens on it anyway.
	const uint8_t broken[] = {1, 1, 0x60, 0};
	SourceBuffer damaged = makeBuffer();
	damaged.setCodecConfig(VideoCodec::Hevc, broken);
	std::vector<Expected> expected;
	pushRecorded(damaged, hevc, 1s, 0, false, expected);

	FFmpegDecoder decoder;
	DecodePlanner planner(decoder);
	planner.load(damaged.clip(Nanoseconds::min(), Nanoseconds::max()));
	CHECK(planner.frameAt(expected.front().time).status == DecodeStatus::InvalidData);
	CHECK(planner.frameAt(expected.back().time).status == DecodeStatus::InvalidData);

	// An hvcC long enough to be read as one, whose first parameter set runs past its end:
	// FFmpeg refuses to open on it.
	std::vector<uint8_t> truncated(32, 0);
	truncated[0] = 1;
	truncated[21] = 3;
	truncated[22] = 1;
	truncated[23] = 32;
	truncated[25] = 1;
	truncated[26] = 0xff;
	truncated[27] = 0xff;
	FFmpegDecoder refusing;
	CHECK(refusing.open(VideoCodec::Hevc, truncated) == DecodeStatus::InvalidData);
	SourceBuffer rejected = makeBuffer();
	rejected.setCodecConfig(VideoCodec::Hevc, truncated);
	expected.clear();
	pushRecorded(rejected, hevc, 1s, 0, false, expected);
	planner.load(rejected.clip(Nanoseconds::min(), Nanoseconds::max()));
	CHECK(planner.frameAt(expected.front().time).status == DecodeStatus::InvalidData);

	SourceBuffer intact = makeBuffer();
	intact.setCodecConfig(VideoCodec::Hevc, hevc.config);
	expected.clear();
	pushRecorded(intact, hevc, 1s, 0, false, expected);
	planner.load(intact.clip(Nanoseconds::min(), Nanoseconds::max()));
	checkFrame(planner, decoder, expected.back());
}

TEST_CASE("the FFmpeg decoder still refuses H.264 packets with a damaged slice or new parameter sets", "[decode]")
{
	const H264Picture run = flatH264Picture(20, 12);
	// One thread, so that each call answers for the packet just sent.
	FFmpegDecoder decoder({.adapterLuid = std::nullopt, .threads = 1});
	DecodedFrame frame;
	REQUIRE(decoder.open(VideoCodec::H264, run.config) == DecodeStatus::Ok);
	REQUIRE(decoder.send(run.keyframe, 0, 0) == DecodeStatus::Ok);
	REQUIRE(decoder.receive(frame) == DecodeStatus::Ok);
	decoder.release(frame);

	const uint8_t damaged[] = {0, 0, 0, 1, 0x65, 0xFF};
	CHECK(decoder.send(damaged, 1, 1) == DecodeStatus::InvalidData);
	// Left out in silence, new parameter sets would have the slices after them decoded
	// with the old ones.
	CHECK(decoder.send(flatH264Picture(22, 12).config, 2, 2) == DecodeStatus::InvalidData);
	CHECK(decoder.receive(frame) == DecodeStatus::NeedMore);
}

namespace {

struct ShownPicture {
	uint32_t width = 0;
	uint32_t height = 0;
	bool fullRange = false;
	ColorMatrix matrix = ColorMatrix::Unspecified;
	std::vector<uint8_t> luma;

	bool operator==(const ShownPicture &) const = default;
};

// The pictures of the packets, on a decoder opened with config that starts again before
// the packet at resetBefore, if there is one. A packet it refuses gives none.
std::vector<ShownPicture> picturesOf(VideoCodec codec, std::span<const uint8_t> config,
				     const std::vector<std::vector<uint8_t>> &packets, size_t resetBefore)
{
	FFmpegDecoder decoder({.adapterLuid = std::nullopt, .threads = 1});
	REQUIRE(decoder.open(codec, config) == DecodeStatus::Ok);
	std::vector<ShownPicture> shown;
	for (size_t i = 0; i < packets.size(); ++i) {
		if (i == resetBefore) {
			REQUIRE(decoder.flush() == DecodeStatus::Ok);
			decoder.reset();
		}
		const auto pts = static_cast<int64_t>(i);
		if (decoder.send(packets[i], pts, pts) != DecodeStatus::Ok) {
			continue;
		}
		DecodedFrame frame;
		while (decoder.receive(frame) == DecodeStatus::Ok) {
			const std::optional<Picture> picture = decoder.picture(frame);
			REQUIRE(picture);
			ShownPicture &each = shown.emplace_back(
				ShownPicture{picture->width, picture->height, picture->fullRange, picture->matrix, {}});
			for (uint32_t row = 0; row < picture->height; ++row) {
				const uint8_t *line = picture->planes[0] + size_t{row} * picture->strides[0];
				each.luma.insert(each.luma.end(), line, line + picture->width);
			}
			decoder.release(frame);
		}
	}
	return shown;
}

} // namespace

TEST_CASE("the FFmpeg decoder takes the configuration's parameter sets back after the stream replaced them", "[decode]")
{
	// Two runs of each codec whose parameter sets have the same numbers: H.264 pictures
	// of two sizes, and HEVC ones of two ranges and matrices.
	struct Run {
		std::vector<uint8_t> sets;
		std::vector<uint8_t> slices;
	};
	const auto h264Run = [](uint32_t mbWidth) {
		H264Picture picture = flatH264Picture(mbWidth, 12);
		return Run{std::move(picture.config), std::move(picture.keyframe)};
	};
	const auto hevcRun = [](const std::string &path) {
		const RecordedRun run = loadRecordedRun(path);
		return Run{run.config, tapeloop::test::withoutParameterSets(run.packets.at(0).data, VideoCodec::Hevc)};
	};
	const auto join = [](std::vector<uint8_t> sets, const std::vector<uint8_t> &slices) {
		sets.insert(sets.end(), slices.begin(), slices.end());
		return sets;
	};
	const VideoCodec codec = GENERATE(VideoCodec::H264, VideoCodec::Hevc);
	const bool replacedAlone = GENERATE(false, true);
	const bool backAlone = GENERATE(false, true);
	const bool reset = GENERATE(false, true);
	const bool hevc = codec == VideoCodec::Hevc;
	CAPTURE(hevc, replacedAlone, backAlone, reset);
	const Run own = hevc ? hevcRun(kHevcPattern) : h264Run(20);
	const Run other = hevc ? hevcRun(kHevcFullRange601) : h264Run(22);

	std::vector<std::vector<uint8_t>> packets{join(own.sets, own.slices)};
	const auto push = [&](const Run &run, bool alone) {
		if (alone) {
			packets.push_back(run.sets);
			packets.push_back(run.slices);
		} else {
			packets.push_back(join(run.sets, run.slices));
		}
	};
	push(other, replacedAlone);
	const size_t back = packets.size();
	push(own, backAlone);
	const size_t resetBefore = reset ? back : packets.size();

	// Without a configuration nothing is left out of the packets.
	const std::vector<ShownPicture> given = picturesOf(codec, {}, packets, resetBefore);
	REQUIRE(given.size() == 3);
	REQUIRE_FALSE((given[1] == given[0]));
	REQUIRE((given[2] == given[0]));
	const std::vector<ShownPicture> shown = picturesOf(codec, own.sets, packets, resetBefore);
	REQUIRE(shown.size() == given.size());
	for (size_t i = 0; i < shown.size(); ++i) {
		CAPTURE(i, shown[i].width, shown[i].fullRange);
		CHECK((shown[i] == given[i]));
	}
}

namespace {

std::vector<uint8_t> readFile(const std::filesystem::path &path)
{
	std::ifstream file(path, std::ios::binary);
	REQUIRE(file);
	return {std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
}

// What the call throws, empty when it throws nothing.
std::string errorOf(const std::function<void()> &call)
{
	try {
		call();
	} catch (const std::exception &e) {
		return e.what();
	}
	return {};
}

int64_t mp4Ticks(Nanoseconds time)
{
	return av_rescale_q_rnd(time.count(), {1, 1'000'000'000}, {1, 120'000}, AV_ROUND_NEAR_INF);
}

// Writes every packet of the clip, at its time from origin.
void writeMp4(const std::filesystem::path &path, const Clip &clip, Nanoseconds origin)
{
	Mp4Writer writer;
	writer.open(path, *clip.gops().front());
	for (const auto &gop : clip.gops()) {
		for (size_t i = 0; i < gop->packets().size(); ++i) {
			writer.write(*gop, i, gop->packets()[i].time - origin);
		}
	}
	writer.finish();
}

// The samples of the MP4 as GOPs again, each run with the configuration of its sample
// entry, as a player reading the file has them.
std::vector<std::shared_ptr<const Gop>> gopsOf(const Mp4Track &track, VideoCodec codec)
{
	GopBuilder builder(kFrameInterval);
	std::vector<std::shared_ptr<const Gop>> gops;
	uint32_t entry = 0;
	for (const Mp4Sample &sample : track.samples) {
		if (sample.sync && !builder.empty()) {
			gops.push_back(builder.seal());
		}
		if (sample.entry != entry) {
			REQUIRE(builder.empty());
			builder.setCodecConfig(
				codec, std::make_shared<const CodecConfig>(track.entries.at(sample.entry - 1).config));
			entry = sample.entry;
		}
		EncodedPacket packet;
		packet.data = sample.data;
		packet.pts = sample.pts;
		packet.dts = sample.dts;
		packet.time = Nanoseconds{av_rescale(sample.pts, 1'000'000'000, track.timescale)};
		packet.keyframe = sample.sync;
		builder.append(packet);
	}
	gops.push_back(builder.seal());
	return gops;
}

std::vector<uint32_t> numbersOf(std::span<const std::shared_ptr<const Gop>> gops)
{
	std::vector<uint32_t> numbers;
	const Clip clip({gops.begin(), gops.end()}, gops.front()->startTime(), gops.back()->lastTime());
	for (const auto &frames : tapeloop::test::decodeGops(clip)) {
		for (const tapeloop::test::DecodedFrame &frame : frames) {
			REQUIRE(frame.frameNumber);
			numbers.push_back(*frame.frameNumber);
		}
	}
	return numbers;
}

std::vector<std::vector<uint8_t>> sorted(std::vector<std::vector<uint8_t>> units)
{
	std::sort(units.begin(), units.end());
	return units;
}

bool isHevcParameterSet(const std::vector<uint8_t> &unit)
{
	const int type = (unit.at(0) >> 1) & 0x3F;
	return type >= 32 && type <= 34;
}

} // namespace

TEST_CASE_METHOD(ObsFixture, "an MP4 holds the packets of an H.264 capture as encoded and plays from the in point",
		 "[decode][export]")
{
	const Clip clip = captureClip(3);
	const auto &gops = clip.gops();
	const Nanoseconds start = gops.front()->startTime();
	const Nanoseconds in = gops.front()->packets()[2].time;
	tapeloop::test::TempDirectory dir;
	// A name that is not ASCII reaches the file as UTF-8.
	const std::filesystem::path path = dir.path() / tapeloop::pathFromUtf8("C\xC3\xA1mara 1.mp4");
	writeMp4(path, clip, in);

	const Mp4Track track = tapeloop::test::readMp4(readFile(path));
	CHECK(track.timescale == 120'000);
	REQUIRE(track.entries.size() == 1);
	CHECK(track.entries[0].type == "avc1");
	CHECK(track.entries[0].width == 640);
	CHECK(track.entries[0].height == 360);
	CHECK(annexBUnits(track.entries[0].config) == annexBUnits(*gops.front()->codecConfig()));
	size_t sample = 0;
	for (const auto &gop : gops) {
		for (size_t i = 0; i < gop->packets().size(); ++i, ++sample) {
			CAPTURE(sample);
			REQUIRE(sample < track.samples.size());
			const Mp4Sample &read = track.samples[sample];
			CHECK(annexBUnits(read.data) == annexBUnits(gop->packetData(i)));
			CHECK(read.sync == (i == 0));
			CHECK(read.entry == 1);
			const Nanoseconds time = gop->packets()[i].time;
			CHECK(read.dts == mp4Ticks(time - in) - mp4Ticks(start - in));
			CHECK(read.pts == read.dts);
		}
	}
	CHECK(sample == track.samples.size());
	// The two frames before the in point are decoded but not shown.
	REQUIRE_FALSE(track.edits.empty());
	CHECK(track.edits.back().mediaTime == mp4Ticks(in - start));
	CHECK(numbersOf(gopsOf(track, VideoCodec::H264)) == numbersOf(gops));
}

TEST_CASE_METHOD(ObsFixture, "an MP4 of HEVC is hvc1, its parameter sets in the sample entry", "[decode][export]")
{
	const RecordedRun run = loadRecordedRun(kHevcPattern);
	SourceBuffer buffer = makeBuffer();
	buffer.setCodecConfig(VideoCodec::Hevc, run.config);
	std::vector<Expected> expected;
	pushRecorded(buffer, run, 1s, 0, true, expected);
	const Clip clip = buffer.clip(Nanoseconds::min(), Nanoseconds::max());
	tapeloop::test::TempDirectory dir;
	const std::filesystem::path path = dir.path() / "hevc.mp4";
	writeMp4(path, clip, clip.gops().front()->startTime());

	const Mp4Track track = tapeloop::test::readMp4(readFile(path));
	REQUIRE(track.entries.size() == 1);
	CHECK(track.entries[0].type == "hvc1");
	CHECK(sorted(annexBUnits(track.entries[0].config)) == sorted(annexBUnits(run.config)));
	REQUIRE(track.samples.size() == run.packets.size());
	for (size_t i = 0; i < run.packets.size(); ++i) {
		CAPTURE(i);
		// hvc1 keeps the parameter sets in the sample entry only.
		std::vector<std::vector<uint8_t>> units = annexBUnits(run.packets[i].data);
		units.erase(std::remove_if(units.begin(), units.end(), isHevcParameterSet), units.end());
		CHECK(annexBUnits(track.samples[i].data) == units);
		CHECK(track.samples[i].sync == run.packets[i].keyframe);
	}
	for (const Mp4Edit &edit : track.edits) {
		CHECK(edit.mediaTime == 0);
	}
	std::vector<uint32_t> numbers;
	for (const Expected &frame : expected) {
		numbers.push_back(frame.number);
	}
	CHECK(numbersOf(gopsOf(track, VideoCodec::Hevc)) == numbers);
}

TEST_CASE_METHOD(ObsFixture, "an MP4 gives each configuration of its codec a sample entry of its own",
		 "[decode][export]")
{
	const RecordedRun first = loadRecordedRun(kHevcPattern);
	const RecordedRun second = loadRecordedRun(kHevcFullRange601);
	REQUIRE(first.config != second.config);
	SourceBuffer buffer = makeBuffer();
	std::vector<Expected> expected;
	buffer.setCodecConfig(VideoCodec::Hevc, first.config);
	pushRecorded(buffer, first, 1s, 0, true, expected);
	// The encoder restarted: a gap, and its pts from zero again.
	const Nanoseconds restart = 1s + kFrameInterval * static_cast<int64_t>(first.packets.size()) + 100ms;
	buffer.setCodecConfig(VideoCodec::Hevc, second.config);
	pushRecorded(buffer, second, restart, 0, true, expected);
	const Clip clip = buffer.clip(Nanoseconds::min(), Nanoseconds::max());
	tapeloop::test::TempDirectory dir;
	const std::filesystem::path path = dir.path() / "two runs.mp4";
	writeMp4(path, clip, 1s);

	const Mp4Track track = tapeloop::test::readMp4(readFile(path));
	REQUIRE(track.entries.size() == 2);
	CHECK(sorted(annexBUnits(track.entries[1].config)) == sorted(annexBUnits(second.config)));
	REQUIRE(track.samples.size() == first.packets.size() + second.packets.size());
	const size_t split = first.packets.size();
	CHECK(track.samples[split - 1].entry == 1);
	CHECK(track.samples[split].entry == 2);
	CHECK(track.samples[split].dts - track.samples[split - 1].dts == mp4Ticks(kFrameInterval + 100ms));
	std::vector<uint32_t> numbers;
	for (const Expected &frame : expected) {
		numbers.push_back(frame.number);
	}
	CHECK(numbersOf(gopsOf(track, VideoCodec::Hevc)) == numbers);
}

TEST_CASE_METHOD(ObsFixture, "an MP4 that cannot be written says why", "[decode][export]")
{
	const RecordedRun run = loadRecordedRun(kHevcPattern);
	SourceBuffer buffer = makeBuffer();
	buffer.setCodecConfig(VideoCodec::Hevc, run.config);
	std::vector<Expected> expected;
	pushRecorded(buffer, run, 1s, 0, true, expected);
	const auto gop = buffer.clip(Nanoseconds::min(), Nanoseconds::max()).gops().front();
	tapeloop::test::TempDirectory dir;

	Mp4Writer writer;
	CHECK_THROWS_AS(writer.write(*gop, 0, Nanoseconds{0}), std::logic_error);
	const std::filesystem::path missing = dir.path() / "missing" / "x.mp4";
	try {
		writer.open(missing, *gop);
		FAIL("a file in a folder that does not exist was opened");
	} catch (const std::runtime_error &e) {
		CHECK(std::string(e.what()).find(tapeloop::utf8FromPath(missing)) != std::string::npos);
	}

	// Packets out of decode order, or two decoded at once, are refused before they reach
	// the file.
	writer.open(dir.path() / "order.mp4", *gop);
	writer.write(*gop, 1, kFrameInterval);
	CHECK(errorOf([&] { writer.write(*gop, 2, Nanoseconds{0}); }) == "the packets are not in decode order");
	CHECK(errorOf([&] { writer.write(*gop, 2, kFrameInterval); }) == "the packets are not in decode order");

	// Pictures whose size cannot be read.
	GopBuilder builder(kFrameInterval);
	builder.setCodecConfig(VideoCodec::H264, nullptr);
	const std::vector<uint8_t> garbage(64, 0x55);
	builder.append({garbage, 0, 0, Nanoseconds{0}, true});
	CHECK_THROWS_AS(writer.open(dir.path() / "garbage.mp4", *builder.seal()), std::runtime_error);
}

namespace {

// The configuration with its SPS cut after the profile, tier and level, well before the
// reference picture sets.
CodecConfig withSpsCut(const CodecConfig &config)
{
	CodecConfig cut;
	for (std::vector<uint8_t> unit : annexBUnits(config)) {
		if (((unit.at(0) >> 1) & 0x3F) == 33) {
			unit.resize(16);
		}
		cut.insert(cut.end(), {0, 0, 0, 1});
		cut.insert(cut.end(), unit.begin(), unit.end());
	}
	return cut;
}

std::shared_ptr<const Gop> hevcKeyframe(const CodecConfig *config, std::span<const uint8_t> data)
{
	GopBuilder builder(kFrameInterval);
	builder.setCodecConfig(VideoCodec::Hevc, config ? std::make_shared<const CodecConfig>(*config) : nullptr);
	builder.append({data, 0, 0, Nanoseconds{0}, true});
	return builder.seal();
}

} // namespace

TEST_CASE_METHOD(ObsFixture, "an MP4 refuses a sequence parameter set cut short", "[decode][export]")
{
	// FFmpeg's muxer reads the sets as it finishes the file. In one cut short it reads
	// counts past the end and can step through billions of values.
	const RecordedRun run = loadRecordedRun(kHevcPattern);
	const std::vector<uint8_t> &keyframe = run.packets.front().data;
	const CodecConfig cut = withSpsCut(run.config);
	REQUIRE(cut.size() < run.config.size());
	const std::string error = "a sequence parameter set is cut short";
	tapeloop::test::TempDirectory dir;
	Mp4Writer writer;

	// In the configuration of the first GOP, before the file is made.
	const std::filesystem::path first = dir.path() / "first.mp4";
	CHECK(errorOf([&] { writer.open(first, *hevcKeyframe(&cut, keyframe)); }) == error);
	CHECK_FALSE(std::filesystem::exists(first));

	// In the configuration of a later GOP.
	const std::shared_ptr<const Gop> whole = hevcKeyframe(&run.config, keyframe);
	writer.open(dir.path() / "later.mp4", *whole);
	writer.write(*whole, 0, Nanoseconds{0});
	CHECK(errorOf([&] { writer.write(*hevcKeyframe(&cut, keyframe), 0, kFrameInterval); }) == error);

	// In the first packet with bytes when the first GOP has no configuration: the muxer
	// takes that packet for one. The whole sets after the cut one give the size.
	std::vector<uint8_t> packet = cut;
	packet.insert(packet.end(), run.config.begin(), run.config.end());
	packet.insert(packet.end(), keyframe.begin(), keyframe.end());
	const std::shared_ptr<const Gop> bare = hevcKeyframe(nullptr, packet);
	writer.open(dir.path() / "bare.mp4", *bare);
	CHECK(errorOf([&] { writer.write(*bare, 0, Nanoseconds{0}); }) == error);
}

TEST_CASE_METHOD(ObsFixture, "an MP4 starts a sample entry at the first packet of its run with bytes",
		 "[decode][export]")
{
	// The muxer drops a packet without bytes, and a new configuration with it.
	const RecordedRun first = loadRecordedRun(kHevcPattern);
	const RecordedRun second = loadRecordedRun(kHevcFullRange601);
	REQUIRE(first.config != second.config);
	const std::shared_ptr<const Gop> before = hevcKeyframe(&first.config, first.packets.front().data);
	GopBuilder builder(kFrameInterval);
	builder.setCodecConfig(VideoCodec::Hevc, std::make_shared<const CodecConfig>(second.config));
	builder.append({{}, 0, 0, Nanoseconds{0}, true});
	builder.append({second.packets.front().data, 1, 1, kFrameInterval, false});
	const std::shared_ptr<const Gop> after = builder.seal();
	tapeloop::test::TempDirectory dir;
	const std::filesystem::path path = dir.path() / "late bytes.mp4";
	Mp4Writer writer;
	writer.open(path, *before);
	writer.write(*before, 0, Nanoseconds{0});
	writer.write(*after, 0, kFrameInterval);
	writer.write(*after, 1, 2 * kFrameInterval);
	writer.finish();

	const Mp4Track track = tapeloop::test::readMp4(readFile(path));
	REQUIRE(track.entries.size() == 2);
	CHECK(sorted(annexBUnits(track.entries[1].config)) == sorted(annexBUnits(second.config)));
	REQUIRE(track.samples.size() == 2);
	CHECK(track.samples[0].entry == 1);
	CHECK(track.samples[1].entry == 2);
}

TEST_CASE_METHOD(ObsFixture, "an MP4 export of packets without bytes fails", "[decode][export]")
{
	// A replay file can list packets of no bytes. In a GOP of only those, the size of the
	// pictures comes from a configuration that holds a whole keyframe after the parameter
	// sets, and the muxer leaves every packet out: the file would have no track.
	const RecordedRun run = loadRecordedRun(kHevcPattern);
	CodecConfig config = run.config;
	config.insert(config.end(), run.packets.front().data.begin(), run.packets.front().data.end());
	GopBuilder builder(kFrameInterval);
	builder.setCodecConfig(VideoCodec::Hevc, std::make_shared<const CodecConfig>(std::move(config)));
	builder.append({{}, 0, 0, Nanoseconds{0}, true});
	builder.append({{}, 1, 1, kFrameInterval, false});
	const std::shared_ptr<const Gop> gop = builder.seal();
	const std::string error = "no packet of the MP4 file holds any bytes";
	tapeloop::test::TempDirectory dir;
	{
		Mp4Writer writer;
		writer.open(dir.path() / "empty.mp4", *gop);
		writer.write(*gop, 0, Nanoseconds{0});
		writer.write(*gop, 1, kFrameInterval);
		CHECK(errorOf([&] { writer.finish(); }) == error);
	}

	// The export publishes no file, and leaves none behind.
	const tapeloop::WrittenReplay written = tapeloop::ReplayWriter().write(
		tapeloop::test::captureOf(dir.path(), {tapeloop::test::sourceOf("a", {gop})}));
	tapeloop::ReplayExporter exporter([] { return std::make_unique<Mp4Writer>(); });
	tapeloop::ExportRequest request;
	request.manifest = written.manifest;
	exporter.exportReplay(request);
	exporter.waitUntilIdle();
	const std::vector<tapeloop::ExportResult> results = exporter.poll();
	REQUIRE(results.size() == 1);
	CHECK(results[0].error == error);
	CHECK(results[0].files.empty());
	CHECK(std::filesystem::is_empty(tapeloop::exportFolderOf(written.manifest)));
}

TEST_CASE_METHOD(ObsFixture, "an MP4 is written to a new file, never over one already there", "[decode][export]")
{
	const RecordedRun run = loadRecordedRun(kHevcPattern);
	SourceBuffer buffer = makeBuffer();
	buffer.setCodecConfig(VideoCodec::Hevc, run.config);
	std::vector<Expected> expected;
	pushRecorded(buffer, run, 1s, 0, true, expected);
	const auto gop = buffer.clip(Nanoseconds::min(), Nanoseconds::max()).gops().front();
	tapeloop::test::TempDirectory dir;
	const std::vector<uint8_t> kept{'k', 'e', 'p', 't'};

	const std::filesystem::path taken = dir.path() / "taken.mp4.part";
	tapeloop::File(taken, tapeloop::File::Mode::CreateNew).writeAt(0, kept);
	Mp4Writer writer;
	CHECK_THROWS_AS(writer.open(taken, *gop), std::runtime_error);
	CHECK(readFile(taken) == kept);

#ifndef _WIN32
	// Nor through a link to a file elsewhere.
	const std::filesystem::path elsewhere = dir.path() / "elsewhere";
	tapeloop::File(elsewhere, tapeloop::File::Mode::CreateNew).writeAt(0, kept);
	const std::filesystem::path link = dir.path() / "link.mp4.part";
	std::filesystem::create_symlink(elsewhere, link);
	CHECK_THROWS_AS(writer.open(link, *gop), std::runtime_error);
	CHECK(readFile(elsewhere) == kept);
#endif

	// The writer still writes a whole file after a refusal.
	const std::filesystem::path path = dir.path() / "new.mp4";
	writeMp4(path, buffer.clip(Nanoseconds::min(), Nanoseconds::max()), 1s);
	CHECK(tapeloop::test::readMp4(readFile(path)).samples.size() == run.packets.size());
}

TEST_CASE_METHOD(ObsFixture, "an MP4 keeps the frames a packet is decoded before it shows", "[decode][export]")
{
	const RecordedRun run = loadRecordedRun(kHevcPattern);
	SourceBuffer buffer = makeBuffer();
	buffer.setCodecConfig(VideoCodec::Hevc, run.config);
	for (size_t i = 0; i < run.packets.size(); ++i) {
		EncodedPacket packet;
		packet.data = run.packets[i].data;
		packet.pts = static_cast<int64_t>(i) + 1;
		packet.dts = static_cast<int64_t>(i);
		packet.time = 1s + kFrameInterval * static_cast<int64_t>(i);
		packet.keyframe = run.packets[i].keyframe;
		buffer.push(packet);
	}
	tapeloop::test::TempDirectory dir;
	const std::filesystem::path path = dir.path() / "offset.mp4";
	writeMp4(path, buffer.clip(Nanoseconds::min(), Nanoseconds::max()), 1s);

	const Mp4Track track = tapeloop::test::readMp4(readFile(path));
	REQUIRE(track.samples.size() == run.packets.size());
	for (size_t i = 0; i < track.samples.size(); ++i) {
		CAPTURE(i);
		CHECK(track.samples[i].pts - track.samples[i].dts == mp4Ticks(kFrameInterval));
		if (i > 0) {
			CHECK(track.samples[i].dts - track.samples[i - 1].dts == mp4Ticks(kFrameInterval));
		}
	}
}

TEST_CASE_METHOD(ObsFixture, "an MP4 export starts a new file where the picture size changes", "[decode][export]")
{
	const Clip large = captureClip(2, 640, 360);
	const Clip small = captureClip(2, 320, 180);
	const auto packetsOf = [](const Clip &clip) {
		size_t packets = 0;
		for (const auto &gop : clip.gops()) {
			packets += gop->packets().size();
		}
		return packets;
	};
	// With no configuration, as from an encoder that puts its parameter sets only in the
	// stream and restarts at another size, the keyframes tell the sizes apart.
	for (const bool inStream : {false, true}) {
		CAPTURE(inStream);
		std::vector<std::shared_ptr<const Gop>> gops;
		if (inStream) {
			SourceBuffer buffer = makeBuffer();
			std::vector<Expected> expected;
			buffer.setCodecConfig(VideoCodec::H264, {});
			pushClip(buffer, large, 1s, 0, true, expected);
			buffer.setCodecConfig(VideoCodec::H264, {});
			pushClip(buffer, small, expected.back().time + 1s, 0, true, expected);
			const Clip both = buffer.clip(Nanoseconds::min(), Nanoseconds::max());
			gops.assign(both.gops().begin(), both.gops().end());
			REQUIRE(gops.size() == large.gops().size() + small.gops().size());
			REQUIRE_FALSE(gops.front()->codecConfig());
			REQUIRE_FALSE(gops.back()->codecConfig());
		} else {
			gops.assign(large.gops().begin(), large.gops().end());
			gops.insert(gops.end(), small.gops().begin(), small.gops().end());
		}
		const size_t split = large.gops().size();
		tapeloop::test::TempDirectory dir;
		{
			Mp4Writer writer;
			writer.open(dir.path() / "probe.mp4", *gops.front());
			CHECK(writer.fits(*gops[1]));
			CHECK_FALSE(writer.fits(*gops[split]));
			// A keyframe without parameter sets decodes with those before it.
			GopBuilder bare(kFrameInterval);
			bare.setCodecConfig(VideoCodec::H264, nullptr);
			const std::vector<uint8_t> keyframe =
				tapeloop::test::withoutParameterSets(gops[split]->packetData(0), VideoCodec::H264);
			bare.append({keyframe, 0, 0, Nanoseconds{0}, true});
			CHECK(writer.fits(*bare.seal()));
		}

		const tapeloop::WrittenReplay written = tapeloop::ReplayWriter().write(
			tapeloop::test::captureOf(dir.path(), {tapeloop::test::sourceOf("a", gops)}));
		tapeloop::ReplayExporter exporter([] { return std::make_unique<Mp4Writer>(); });
		tapeloop::ExportRequest request;
		request.manifest = written.manifest;
		exporter.exportReplay(request);
		exporter.waitUntilIdle();
		const std::vector<tapeloop::ExportResult> results = exporter.poll();
		REQUIRE(results.size() == 1);
		REQUIRE(results[0].error.empty());
		REQUIRE(results[0].files.size() == 2);
		const Mp4Track first = tapeloop::test::readMp4(readFile(results[0].files[0]));
		REQUIRE(first.entries.size() == 1);
		CHECK(first.entries[0].width == 640);
		CHECK(first.entries[0].height == 360);
		CHECK(first.samples.size() == packetsOf(large));
		const Mp4Track second = tapeloop::test::readMp4(readFile(results[0].files[1]));
		REQUIRE(second.entries.size() == 1);
		CHECK(second.entries[0].width == 320);
		CHECK(second.entries[0].height == 180);
		CHECK(second.samples.size() == packetsOf(small));
	}
}
