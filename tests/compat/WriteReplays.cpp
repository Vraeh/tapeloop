// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "core/AudioEncoder.hpp"
#include "core/AudioRing.hpp"
#include "core/AudioRun.hpp"
#include "core/Clip.hpp"
#include "core/Gop.hpp"
#include "core/MediaTime.hpp"
#include "core/ReplayExport.hpp"
#include "core/ReplayFormat.hpp"
#include "core/ReplayWriter.hpp"

#include "FakeAudioEncoder.hpp"
#include "Listing.hpp"
#include "SyntheticEncoder.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace {

namespace fs = std::filesystem;
using namespace tapeloop;

constexpr int64_t kGopLength = 5;
constexpr AudioFormat kStereo{48000, 2, 2};

void require(bool holds, const std::string &what)
{
	if (!holds) {
		throw std::runtime_error(what);
	}
}

struct Camera {
	std::string key;
	std::string name;
	std::vector<std::shared_ptr<const Gop>> gops;
};

Camera makeCamera(const std::string &name, size_t gopCount, VideoCodec codec, CodecConfig config, size_t frameSize)
{
	test::SyntheticEncoder encoder(
		{.gopLength = kGopLength, .keyframeSize = 4 * frameSize, .frameSize = frameSize});
	GopBuilder builder(encoder.frameDuration());
	builder.setCodecConfig(codec, std::make_shared<const CodecConfig>(std::move(config)));
	Camera camera{"key of " + name, name, {}};
	for (size_t gop = 0; gop < gopCount; ++gop) {
		for (int64_t frame = 0; frame < kGopLength; ++frame) {
			builder.append(encoder.next());
		}
		camera.gops.push_back(builder.seal());
	}
	return camera;
}

// The sound since time zero. Its encoder holds the last packets back until it has the
// samples after them.
class Sound {
public:
	Sound()
	{
		require(encoder_.start(kStereo, Nanoseconds{0}) == AudioEncodeStatus::Ok, "no audio encoder");
		ring_.startRun(encoder_.run());
	}

	void recordUntil(Nanoseconds time)
	{
		const auto frames = static_cast<uint32_t>(time.count() * 48 / 1'000'000 - frames_);
		require(test::encodeSilence(encoder_, frames, sink_) == AudioEncodeStatus::Ok && sink_.refused == 0,
			"the audio was not kept");
		frames_ += frames;
	}

	void addTo(Clip &clip) const { clip.setAudio(ring_.clip(clip.startTime(), clip.endTime())); }

private:
	test::FakeAudioEncoder encoder_;
	AudioRing ring_;
	test::RingSink sink_{ring_};
	int64_t frames_ = 0;
};

// The first GOPs of each camera, from its second frame to the one before the last, so that
// the frames to show are not all that is stored.
ReplayCapture captureOf(const fs::path &folder, const std::string &stem, const std::vector<Camera> &cameras,
			size_t gopCount, const Sound *sound)
{
	ReplayCapture capture;
	capture.id = newReplayId();
	capture.folder = folder;
	capture.stem = stem;
	capture.capturedAtUtc = 1'791'600'000'000'000'000;
	for (const Camera &camera : cameras) {
		const auto first = camera.gops.begin();
		const std::vector<std::shared_ptr<const Gop>> gops(first,
								   first + static_cast<std::ptrdiff_t>(gopCount));
		Clip clip(gops, gops.front()->packets()[1].time, gops.back()->packets()[kGopLength - 2].time);
		if (sound) {
			sound->addTo(clip);
		}
		capture.sources.push_back({camera.key, camera.name, std::move(clip)});
	}
	capture.start = capture.sources.front().clip.in();
	capture.end = capture.sources.front().clip.out();
	capture.capturedAtClock = capture.end;
	capture.tags = {"goal", stem};
	return capture;
}

// From the capture, not from what the writer says that it wrote.
void writeListing(const fs::path &manifest, const ReplayCapture &capture)
{
	std::ofstream out(compat::listingOf(manifest), std::ios::binary);
	compat::listReplay(out, capture.capturedAtUtc, capture.capturedAtClock, capture.start, capture.end);
	for (const std::string &tag : capture.tags) {
		compat::listTag(out, tag);
	}
	for (const CaptureSource &source : capture.sources) {
		compat::listSource(out, source.key, source.name, source.clip.in(), source.clip.out());
		for (const std::shared_ptr<const Gop> &gop : source.clip.gops()) {
			compat::listGop(out, *gop);
		}
	}
	out.close();
	require(out.good(), "cannot write a listing");
}

bool everyGopHasAudio(const ReplayIndex &index, bool audio)
{
	return std::ranges::all_of(index.sources, [audio](const StoredSource &source) {
		return std::ranges::all_of(source.gops,
					   [audio](const StoredGop &gop) { return (gop.audioSize != 0) == audio; });
	});
}

// An export goes to a folder inside the broadcast's, which a scan leaves out, so it is
// moved to one of its own.
fs::path exportTo(const fs::path &folder, const WrittenReplay &replay, const ReplayCapture &capture)
{
	ExportRequest request;
	request.format = ExportFormat::Replay;
	request.manifest = replay.manifest;
	request.tags = capture.tags;
	ReplayExporter exporter;
	exporter.exportReplay(std::move(request));
	exporter.waitUntilIdle();
	const ExportResult result = exporter.poll().at(0);
	require(result.error.empty(), result.error);
	const fs::path &file = result.files.at(0);
	const fs::path moved = folder / file.filename();
	fs::create_directories(folder);
	fs::rename(file, moved);
	writeListing(moved, capture);
	return moved;
}

void writeReplays(const fs::path &base)
{
	constexpr size_t kFirstGops = 4;
	constexpr size_t kAllGops = 7;
	const std::vector<Camera> cameras = {
		makeCamera("Wide", kAllGops, VideoCodec::H264, {0, 0, 0, 1, 0x67, 0x42}, 700),
		makeCamera("Goal line", kAllGops, VideoCodec::Hevc, {0, 0, 0, 1, 0x40, 0x01, 0x0c}, 450)};
	const fs::path broadcast = base / "Broadcast";
	// Small enough for each camera to fill several segments.
	ReplayWriter writer({.segmentBytes = 32 << 10});
	const auto write = [&](const ReplayCapture &capture) {
		WrittenReplay written = writer.write(capture);
		writeListing(written.manifest, capture);
		return written;
	};

	const ReplayCapture silent = captureOf(broadcast, "Without audio", cameras, kFirstGops, nullptr);
	const WrittenReplay writtenSilent = write(silent);

	Sound sound;
	sound.recordUntil(cameras.front().gops[kFirstGops - 1]->endTime());
	const WrittenReplay writtenFirst = write(captureOf(broadcast, "With audio", cameras, kFirstGops, &sound));

	sound.recordUntil(cameras.front().gops.back()->endTime());
	const ReplayCapture later = captureOf(broadcast, "With audio, later", cameras, kAllGops, &sound);
	const WrittenReplay writtenLater = write(later);

	const fs::path exported = base / "Exported";
	const fs::path exportedSilent = exportTo(exported, writtenSilent, silent);
	const fs::path exportedLater = exportTo(exported, writtenLater, later);

	// The replays are only worth reading back while they are what their names say.
	require(everyGopHasAudio(writtenSilent.index, false) && everyGopHasAudio(writtenFirst.index, true) &&
			everyGopHasAudio(writtenLater.index, true),
		"the stored replays do not have the audio they should");
	const std::optional<ReplayIndex> indexSilent = readReplayIndex(exportedSilent);
	const std::optional<ReplayIndex> indexLater = readReplayIndex(exportedLater);
	require(indexSilent && everyGopHasAudio(*indexSilent, false) && indexLater &&
			everyGopHasAudio(*indexLater, true),
		"the exported replays do not have the audio they should");
	const std::vector<StoredGop> &gopsFirst = writtenFirst.index.sources.front().gops;
	const std::vector<StoredGop> &gopsLater = writtenLater.index.sources.front().gops;
	require(gopsLater.back().segment > gopsLater.front().segment, "a camera has one segment only");
	const StoredGop &last = gopsFirst.back();
	const StoredGop &again = gopsLater[kFirstGops - 1];
	require(last.segment != again.segment || last.offset != again.offset,
		"no GOP was stored again for the end of its audio");
	require(gopsFirst.front().segment == gopsLater.front().segment &&
			gopsFirst.front().offset == gopsLater.front().offset,
		"the replays share no GOP");
}

} // namespace

int main(int argc, char **argv)
{
	if (argc != 2) {
		std::fprintf(stderr, "usage: write-replays <new folder>\n");
		return 2;
	}
	try {
		writeReplays(argv[1]);
	} catch (const std::exception &e) {
		std::fprintf(stderr, "Cannot write the replays: %s\n", e.what());
		return 1;
	}
	return 0;
}
