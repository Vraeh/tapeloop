// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "../core/TempDirectory.hpp"
#include "AacAudio.hpp"
#include "Mp4Reader.hpp"
#include "ObsFixture.hpp"
#include "PlayerClips.hpp"

#include "core/AacConfig.hpp"
#include "decode/FFmpegHeaders.hpp"
#include "decode/Mp4Writer.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/mem.h>
}

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <vector>

using tapeloop::AudioFormat;
using tapeloop::Clip;
using tapeloop::Nanoseconds;
using tapeloop::decode::Mp4Writer;
using tapeloop::test::captureClip;
using tapeloop::test::Encoded;
using tapeloop::test::encodeRun;
using tapeloop::test::Mp4Sample;
using tapeloop::test::Mp4Track;
using tapeloop::test::ObsFixture;
using tapeloop::test::Planes;
using tapeloop::test::program;
using tapeloop::test::readMp4;
using tapeloop::test::readMp4Audio;

namespace {

constexpr int64_t kPacket = 1024;

std::vector<uint8_t> readFile(const std::filesystem::path &path)
{
	tapeloop::File file(path, tapeloop::File::Mode::ReadOnly);
	std::vector<uint8_t> bytes(static_cast<size_t>(file.size()));
	REQUIRE(file.readAt(0, bytes) == bytes.size());
	return bytes;
}

// What a player gives of the sound, from the time the pictures start: the packets of the
// track decoded one after another, less what the edit list skips.
Planes playedAudio(const Mp4Track &track)
{
	REQUIRE(track.entries.size() == 1);
	const std::vector<uint8_t> &config = track.entries[0].config;
	AVCodecContext *context = avcodec_alloc_context3(avcodec_find_decoder(AV_CODEC_ID_AAC));
	REQUIRE(context);
	context->extradata = static_cast<uint8_t *>(av_mallocz(config.size() + AV_INPUT_BUFFER_PADDING_SIZE));
	std::memcpy(context->extradata, config.data(), config.size());
	context->extradata_size = static_cast<int>(config.size());
	REQUIRE(avcodec_open2(context, nullptr, nullptr) == 0);
	AVPacket *packet = av_packet_alloc();
	AVFrame *frame = av_frame_alloc();
	Planes planes(track.entries[0].channels);
	for (const Mp4Sample &sample : track.samples) {
		REQUIRE(sample.duration == kPacket);
		REQUIRE(av_new_packet(packet, static_cast<int>(sample.data.size())) == 0);
		std::memcpy(packet->data, sample.data.data(), sample.data.size());
		REQUIRE(avcodec_send_packet(context, packet) == 0);
		REQUIRE(avcodec_receive_frame(context, frame) == 0);
		REQUIRE(frame->nb_samples == kPacket);
		REQUIRE(frame->ch_layout.nb_channels == static_cast<int>(planes.size()));
		REQUIRE(frame->format == AV_SAMPLE_FMT_FLTP);
		for (size_t channel = 0; channel < planes.size(); ++channel) {
			const auto *samples = reinterpret_cast<const float *>(frame->extended_data[channel]);
			planes[channel].insert(planes[channel].end(), samples, samples + frame->nb_samples);
		}
		av_packet_unref(packet);
		av_frame_unref(frame);
	}
	av_frame_free(&frame);
	av_packet_free(&packet);
	avcodec_free_context(&context);

	REQUIRE(track.edits.size() == 1);
	for (std::vector<float> &plane : planes) {
		REQUIRE(track.edits[0].mediaTime <= static_cast<int64_t>(plane.size()));
		plane.erase(plane.begin(), plane.begin() + static_cast<ptrdiff_t>(track.edits[0].mediaTime));
	}
	return planes;
}

void writeVideo(Mp4Writer &writer, const Clip &clip)
{
	for (const auto &gop : clip.gops()) {
		for (size_t i = 0; i < gop->packets().size(); ++i) {
			writer.write(*gop, i, gop->packets()[i].time - clip.startTime());
		}
	}
}

} // namespace

TEST_CASE_METHOD(ObsFixture, "an MP4 has the packets of the sound as encoded, in a track of its own",
		 "[decode][export][audio]")
{
	const AudioFormat format =
		GENERATE(AudioFormat{48000, 1, 1}, AudioFormat{48000, 2, 2}, AudioFormat{44100, 2, 2},
			 AudioFormat{48000, 3, 3}, AudioFormat{48000, 4, 4}, AudioFormat{48000, 5, 5},
			 AudioFormat{48000, 6, 6}, AudioFormat{44100, 8, 8}, AudioFormat{96000, 2, 2});
	CAPTURE(format.sampleRate, format.channels);
	const Clip clip = captureClip(1);
	const Planes sound = program(format.channels, format.sampleRate, format.sampleRate / 2);
	const Encoded encoded = encodeRun(format, sound);
	REQUIRE(encoded.packets.at(0).preroll);
	tapeloop::test::TempDirectory dir;
	const std::filesystem::path path = dir.path() / "sound.mp4";

	Mp4Writer writer;
	writer.open(path, *clip.gops().front(), format);
	int64_t next = -kPacket;
	for (const auto &packet : encoded.packets) {
		writer.writeAudio(packet.data, next);
		next += kPacket;
	}
	writeVideo(writer, clip);
	writer.finish();

	const std::vector<uint8_t> file = readFile(path);
	CHECK(tapeloop::test::mp4TrackCount(file) == 2);
	CHECK(readMp4(file).samples.size() == clip.gops().front()->packets().size() * clip.gops().size());
	const std::optional<Mp4Track> track = readMp4Audio(file);
	REQUIRE(track);
	CHECK(track->timescale == format.sampleRate);
	REQUIRE(track->entries.size() == 1);
	CHECK(track->entries[0].type == "mp4a");
	CHECK(track->entries[0].channels == format.channels);
	const auto config = tapeloop::aacLcConfig(format);
	REQUIRE(config);
	CHECK(std::ranges::equal(track->entries[0].config, *config));
	REQUIRE(track->samples.size() == encoded.packets.size());
	for (size_t i = 0; i < track->samples.size(); ++i) {
		CAPTURE(i);
		const Mp4Sample &sample = track->samples[i];
		CHECK(sample.data == encoded.packets[i].data);
		CHECK(sample.dts == static_cast<int64_t>(i) * kPacket);
		CHECK(sample.pts == sample.dts);
		CHECK(sample.duration == kPacket);
		CHECK(sample.roll == -1);
	}
	REQUIRE(track->edits.size() == 1);
	CHECK(track->edits[0].mediaTime == kPacket);

	// The sample the edit list starts at is the first of the sound.
	const Planes played = playedAudio(*track);
	const Planes decoded = tapeloop::test::decodeSlice(tapeloop::test::sliceOf(encoded)).planes;
	REQUIRE(played.size() == decoded.size());
	for (size_t channel = 0; channel < played.size(); ++channel) {
		REQUIRE(played[channel].size() >= decoded[channel].size());
		CHECK(std::equal(decoded[channel].begin(), decoded[channel].end(), played[channel].begin()));
	}
}

TEST_CASE_METHOD(ObsFixture, "an MP4 without sound has the video track alone", "[decode][export][audio]")
{
	const Clip clip = captureClip(1);
	tapeloop::test::TempDirectory dir;
	const std::filesystem::path path = dir.path() / "silent.mp4";
	Mp4Writer writer;
	writer.open(path, *clip.gops().front(), std::nullopt);
	const std::vector<uint8_t> packet(4, 0x21);
	CHECK_THROWS_AS(writer.writeAudio(packet, 0), std::logic_error);
	writeVideo(writer, clip);
	writer.finish();

	const std::vector<uint8_t> file = readFile(path);
	CHECK(tapeloop::test::mp4TrackCount(file) == 1);
	CHECK_FALSE(readMp4Audio(file));
}

TEST_CASE_METHOD(ObsFixture, "an MP4 takes the sound in order whatever the time of the video",
		 "[decode][export][audio]")
{
	const Clip clip = captureClip(1);
	const Encoded encoded = encodeRun({48000, 2, 2}, program(2, 48000, 9600));
	tapeloop::test::TempDirectory dir;
	Mp4Writer writer;
	writer.open(dir.path() / "first.mp4", *clip.gops().front(), AudioFormat{48000, 2, 2});
	writeVideo(writer, clip);
	writer.writeAudio(encoded.packets[0].data, 0);
	writer.writeAudio(encoded.packets[1].data, kPacket);
	CHECK_THROWS_AS(writer.writeAudio(encoded.packets[2].data, kPacket), std::runtime_error);
	CHECK_THROWS_AS(writer.writeAudio(encoded.packets[2].data, 0), std::runtime_error);
	// Another file starts over.
	writer.open(dir.path() / "second.mp4", *clip.gops().front(), AudioFormat{48000, 2, 2});
	CHECK_NOTHROW(writer.writeAudio(encoded.packets[0].data, -kPacket));
}

TEST_CASE_METHOD(ObsFixture, "an MP4 refuses a sound AAC cannot hold and leaves no file", "[decode][export][audio]")
{
	const AudioFormat format =
		GENERATE(AudioFormat{47999, 2, 2}, AudioFormat{48000, 7, 7}, AudioFormat{0, 2, 2}, AudioFormat{});
	const Clip clip = captureClip(1);
	tapeloop::test::TempDirectory dir;
	const std::filesystem::path path = dir.path() / "refused.mp4";
	Mp4Writer writer;
	CHECK_THROWS_AS(writer.open(path, *clip.gops().front(), format), std::runtime_error);
	CHECK_FALSE(std::filesystem::exists(path));
}
