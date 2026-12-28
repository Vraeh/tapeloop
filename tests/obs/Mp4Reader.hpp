// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <vector>

// Reads back the video track and the audio track of an MP4 the export wrote, box by box,
// since the plugin's FFmpeg has no demuxer. Only what the tests check is read; anything
// else is skipped.
namespace tapeloop::test {

struct Mp4SampleEntry {
	// "avc1", "hvc1" or "mp4a".
	std::string type;
	uint16_t width = 0;
	uint16_t height = 0;
	uint16_t channels = 0;
	uint32_t sampleRate = 0;
	// The parameter sets of its avcC or hvcC, in Annex B, or the AudioSpecificConfig of its
	// esds, as a decoder takes them.
	std::vector<uint8_t> config;
	// The size of the length before each NAL unit of a sample. Zero for audio, which has none.
	size_t lengthSize = 4;
};

struct Mp4Sample {
	// A sample of video in Annex B, its lengths turned into start codes.
	std::vector<uint8_t> data;
	// 1-based, as the sample-to-chunk table counts sample entries.
	uint32_t entry = 0;
	int64_t dts = 0;
	int64_t pts = 0;
	int64_t duration = 0;
	bool sync = false;
	// How many samples of the track lie between it and the one it is grouped to by "roll":
	// -1 means that decoding from it needs the one before. Zero without a group.
	int16_t roll = 0;
};

struct Mp4Edit {
	int64_t duration = 0;
	int64_t mediaTime = 0;
};

struct Mp4Track {
	uint32_t movieTimescale = 0;
	uint32_t timescale = 0;
	std::vector<Mp4SampleEntry> entries;
	std::vector<Mp4Sample> samples;
	std::vector<Mp4Edit> edits;
};

// The video track. Throws std::runtime_error for a file it cannot follow.
Mp4Track readMp4(std::span<const uint8_t> file);

// The audio track, if there is one. Throws as readMp4() does.
std::optional<Mp4Track> readMp4Audio(std::span<const uint8_t> file);

size_t mp4TrackCount(std::span<const uint8_t> file);

// The NAL units of an Annex B packet, start codes left out.
std::vector<std::vector<uint8_t>> annexBUnits(std::span<const uint8_t> packet);

} // namespace tapeloop::test
