// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "../core/StoredReplays.hpp"
#include "../core/TempDirectory.hpp"
#include "AacAudio.hpp"
#include "Mp4Reader.hpp"
#include "ObsFixture.hpp"
#include "PlayerClips.hpp"

#include "core/AacConfig.hpp"
#include "core/AudioRing.hpp"
#include "core/MediaTime.hpp"
#include "core/ReplayExport.hpp"
#include "core/ReplayWriter.hpp"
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
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <utility>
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

// All the sound of the track: its packets decoded one after another.
Planes decodedAudio(const Mp4Track &track)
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
	return planes;
}

// What a player gives of the sound, from the time the pictures start.
Planes playedAudio(const Mp4Track &track)
{
	Planes planes = decodedAudio(track);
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

int64_t samplesIn(Nanoseconds time, const AudioFormat &format)
{
	return tapeloop::rescale(time.count(), tapeloop::kNanosecondTimebase,
				 {1, static_cast<int32_t>(format.sampleRate)});
}

// The only MP4 of a replay of this clip, with this sound around it.
std::vector<uint8_t> exported(Clip clip, const Encoded &sound)
{
	tapeloop::AudioRing ring;
	tapeloop::test::pushRun(ring, sound);
	clip.setAudio(ring.clip(clip.startTime(), clip.endTime()));
	tapeloop::test::TempDirectory dir;
	const tapeloop::WrittenReplay written = tapeloop::ReplayWriter().write(
		tapeloop::test::captureOf(dir.path(), {{"a", "Camera a", std::move(clip)}}));
	tapeloop::ReplayExporter exporter([] { return std::make_unique<Mp4Writer>(); });
	tapeloop::ExportRequest request;
	request.format = tapeloop::ExportFormat::Mp4;
	request.manifest = written.manifest;
	exporter.exportReplay(std::move(request));
	exporter.waitUntilIdle();
	const std::vector<tapeloop::ExportResult> results = exporter.poll();
	REQUIRE(results.size() == 1);
	CAPTURE(results[0].error);
	REQUIRE(results[0].files.size() == 1);
	return readFile(results[0].files[0]);
}

// When a player shows each frame from this time of the track on.
std::vector<Nanoseconds> framesFrom(const Mp4Track &track, int64_t mediaTime)
{
	std::vector<Nanoseconds> shown;
	for (const Mp4Sample &sample : track.samples) {
		const int64_t time = sample.pts - mediaTime;
		if (time >= 0) {
			shown.push_back(Nanoseconds{tapeloop::rescale(time, {1, static_cast<int32_t>(track.timescale)},
								      tapeloop::kNanosecondTimebase)});
		}
	}
	std::ranges::sort(shown);
	return shown;
}

// When a player shows each frame, less those the edit list skips.
std::vector<Nanoseconds> shownFrames(const Mp4Track &track)
{
	REQUIRE(track.edits.size() == 1);
	return framesFrom(track, track.edits[0].mediaTime);
}

std::vector<Nanoseconds> frameTimes(const Clip &clip)
{
	std::vector<Nanoseconds> times;
	for (const auto &gop : clip.gops()) {
		for (const auto &packet : gop->packets()) {
			times.push_back(packet.time);
		}
	}
	std::ranges::sort(times);
	return times;
}

void clapAt(std::vector<float> &plane, int64_t sample)
{
	plane.at(static_cast<size_t>(sample)) = 0.9f;
}

int64_t loudest(std::span<const float> plane)
{
	const auto quieter = [](float a, float b) {
		return std::abs(a) < std::abs(b);
	};
	return std::ranges::max_element(plane, quieter) - plane.begin();
}

} // namespace

TEST_CASE_METHOD(ObsFixture, "a replay exported to MP4 is heard in time with its pictures", "[decode][export][audio]")
{
	const AudioFormat format = GENERATE(AudioFormat{44100, 1, 1}, AudioFormat{48000, 2, 2},
					    AudioFormat{48000, 3, 3}, AudioFormat{48000, 4, 4},
					    AudioFormat{44100, 5, 5}, AudioFormat{48000, 6, 6},
					    AudioFormat{48000, 8, 8});
	CAPTURE(format.sampleRate, format.channels);
	const Clip whole = captureClip(4);
	const std::vector<Nanoseconds> frames = frameTimes(whole);
	// From the middle of a GOP and of a packet.
	constexpr size_t kIn = 12;
	REQUIRE(kIn < whole.gops().front()->packets().size());
	const Clip clip({whole.gops().begin(), whole.gops().end()}, frames.at(kIn), frames.back());
	const bool soundBefore = GENERATE(true, false);
	CAPTURE(soundBefore);
	const Nanoseconds start = soundBefore ? clip.startTime() - Nanoseconds{500'123'457}
					      : clip.in() + Nanoseconds{5'123'457};
	// A clap in each channel, each with a picture of its own, and one in all of them before
	// the in point.
	constexpr size_t kPictureBefore = 5;
	Planes sound = tapeloop::test::silence(format.channels, format.sampleRate * 3);
	const auto pictureOf = [](size_t channel) {
		return kIn + 5 + 3 * channel;
	};
	for (size_t channel = 0; channel < sound.size(); ++channel) {
		clapAt(sound[channel], samplesIn(frames.at(pictureOf(channel)) - start, format));
		if (soundBefore) {
			clapAt(sound[channel], samplesIn(frames.at(kPictureBefore) - start, format));
		}
	}

	const std::vector<uint8_t> file = exported(clip, encodeRun(format, sound, start));
	const Mp4Track video = readMp4(file);
	const std::vector<Nanoseconds> shown = shownFrames(video);
	REQUIRE(shown.size() == frames.size() - kIn);
	const std::optional<Mp4Track> track = readMp4Audio(file);
	REQUIRE(track);
	const Planes played = playedAudio(*track);
	REQUIRE(played.size() == format.channels);
	// AAC takes the highs out of the LFE, and that moves its peak by three samples.
	constexpr int64_t kPeakError = 4;
	for (size_t channel = 0; channel < played.size(); ++channel) {
		CAPTURE(channel);
		CHECK(std::abs(loudest(played[channel]) - samplesIn(shown[pictureOf(channel) - kIn], format)) <=
		      kPeakError);
	}
	const auto length = static_cast<int64_t>(played[0].size());
	const int64_t shownLength = samplesIn(clip.endTime() - clip.in(), format);
	CHECK(length >= shownLength);
	CHECK(length < shownLength + kPacket);

	// A program that ignores the edit lists plays both tracks from their first packet.
	const std::vector<Nanoseconds> allFrames = framesFrom(video, 0);
	REQUIRE(allFrames.size() == frames.size());
	const Planes wholeSound = decodedAudio(*track);
	const auto late = [&](int64_t clap, size_t picture) {
		return clap - samplesIn(allFrames.at(picture) - allFrames.front(), format);
	};
	const auto inPoint = static_cast<size_t>(track->edits[0].mediaTime);
	for (size_t channel = 0; channel < wholeSound.size(); ++channel) {
		CAPTURE(channel);
		const std::span<const float> plane = wholeSound[channel];
		const int64_t clap =
			late(static_cast<int64_t>(inPoint) + loudest(plane.subspan(inPoint)), pictureOf(channel));
		CHECK(clap >= kPacket - kPeakError);
		CHECK(clap <= 2 * kPacket + kPeakError);
		const std::span<const float> before = plane.first(inPoint);
		if (soundBefore) {
			CHECK(std::abs(late(loudest(before), kPictureBefore) - clap) <= kPeakError);
		} else {
			CHECK(std::ranges::all_of(before, [](float sample) { return sample == 0.0f; }));
		}
	}
}

TEST_CASE_METHOD(ObsFixture, "an MP4 of a replay whose sound starts late is silent until then",
		 "[decode][export][audio]")
{
	const AudioFormat format{48000, 2, 2};
	const Clip clip = captureClip(3);
	const std::vector<Nanoseconds> frames = frameTimes(clip);
	const Nanoseconds start = frames.at(10) + Nanoseconds{3'123'457};
	const Nanoseconds end = frames.at(20);
	Planes sound = tapeloop::test::silence(2, static_cast<size_t>(samplesIn(end - start, format)));
	for (std::vector<float> &plane : sound) {
		clapAt(plane, samplesIn(frames.at(15) - start, format));
	}

	const std::vector<uint8_t> file = exported(clip, encodeRun(format, sound, start));
	const std::optional<Mp4Track> track = readMp4Audio(file);
	REQUIRE(track);
	const std::vector<Nanoseconds> shown = shownFrames(readMp4(file));
	const Planes played = playedAudio(*track);
	CHECK(played[0].size() >= static_cast<size_t>(samplesIn(clip.endTime() - clip.in(), format)));
	for (const std::vector<float> &plane : played) {
		// The packets of the run take the nearest place after those of silence before it.
		CHECK(std::abs(loudest(plane) - samplesIn(shown.at(15), format)) <= kPacket / 2 + 1);
		const auto before = std::span(plane).first(static_cast<size_t>(samplesIn(shown.at(10), format)));
		CHECK(std::ranges::all_of(before, [](float sample) { return sample == 0.0f; }));
	}
}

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
