// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

#include "core/AudioSlice.hpp"
#include "core/CapturedAudio.hpp"
#include "core/MediaTime.hpp"

#include <cstdint>
#include <limits>
#include <span>
#include <vector>

namespace tapeloop {

// Lays the audio of a replay out as the sound track of one video file, where the packets
// follow each other without a gap and each lasts 1024 samples.
//
// The first packets heard keep their exact time, if no silence was put before them. After
// silence, or where another run starts, the packets go to the nearest place that is free, so
// they can be up to half a packet early or late. That is never added up along the file. Where
// a run starts within half a packet of the end of the one before, or goes back over it, the
// place of its first packet can be taken, and that packet is left out.
//
// The track starts one or two packets before the first picture, which can be well before the
// start of the file. The edit list of the file skips all of that. A program that ignores edit
// lists plays both tracks from their first packet, and that keeps them in time.
class ExportAudio {
public:
	struct Packet {
		std::span<const uint8_t> data;
		// Of its first sample, counted from the start of the file.
		int64_t sample = 0;
	};

	// aacLcConfig() must have a configuration for the format. The file starts at `start`, and
	// `lead` is what is heard until then from its first picture on.
	ExportAudio(const AudioFormat &format, Nanoseconds firstPicture, Nanoseconds start, AudioSlice lead);

	// The packets that come next, given what is heard until `end`. The slices of a file
	// follow each other, and an empty one is silence. It can hold the last silent packets
	// back, since the next slice may have to start before `end`. Valid until the next call.
	std::span<const Packet> add(AudioSlice slice, Nanoseconds end);

	// The packets missing until the end of the file. Valid until the next call.
	std::span<const Packet> finish(Nanoseconds end);

private:
	int64_t sampleAt(Nanoseconds time) const noexcept;
	// Adds all that goes before the start, given the time of a packet to keep exact.
	void startTrack(int64_t sample);
	void place(const EncodedAudioPacket &packet, int64_t sample);
	void addSilence(int64_t packets);

	AudioFormat format_;
	Nanoseconds firstPicture_;
	Nanoseconds start_;
	AudioSlice lead_;
	std::vector<uint8_t> silence_;
	int64_t silenceLeft_;

	bool started_ = false;
	// Where the next packet goes.
	int64_t next_;
	// The time of the last packet that is not silence, in samples like `next_`.
	int64_t last_ = std::numeric_limits<int64_t>::min();

	AudioSlice slice_;
	std::vector<Packet> packets_;
};

} // namespace tapeloop
