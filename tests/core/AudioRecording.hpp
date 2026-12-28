// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

#include "core/AudioBlock.hpp"
#include "core/AudioRing.hpp"
#include "core/CapturedAudio.hpp"
#include "core/MediaTime.hpp"
#include "core/ReplayWriter.hpp"

#include "FakeAudioEncoder.hpp"

#include <catch2/catch_test_macros.hpp>

#include <cstdint>
#include <memory>
#include <vector>

namespace tapeloop::test {

inline constexpr AudioFormat kStereo{48000, 2, 2};

// The audio as it is recorded while captures are taken: its encoder holds the last packets
// back until it has the samples after them.
class Recording {
public:
	explicit Recording(Nanoseconds start, bool realConfig = false)
	{
		encoder_.realConfig = realConfig;
		startRun(start);
	}

	// Ends the run there is, with the samples it has.
	void startRun(Nanoseconds start, const AudioFormat &format = kStereo)
	{
		if (encoder_.run()) {
			REQUIRE(encoder_.finish(sink_) == AudioEncodeStatus::Ok);
		}
		REQUIRE(encoder_.start(format, start) == AudioEncodeStatus::Ok);
		ring_.startRun(encoder_.run());
		start_ = start;
		frames_ = 0;
	}

	void recordUntil(Nanoseconds time)
	{
		const int64_t rate = encoder_.run()->format.sampleRate;
		const auto frames = static_cast<uint32_t>((time - start_).count() * rate / 1'000'000'000 - frames_);
		REQUIRE(encodeSilence(encoder_, frames, sink_) == AudioEncodeStatus::Ok);
		REQUIRE(sink_.refused == 0);
		frames_ += frames;
	}

	AudioRing &ring() noexcept { return ring_; }

	std::vector<std::shared_ptr<const AudioBlock>> blocks() const
	{
		return ring_.clip(Nanoseconds::min(), Nanoseconds::max());
	}

	// The source with the audio there is now, as a capture takes it.
	CaptureSource addedTo(CaptureSource source) const
	{
		source.clip.setAudio(ring_.clip(source.clip.startTime(), source.clip.endTime()));
		return source;
	}

private:
	Nanoseconds start_{0};
	FakeAudioEncoder encoder_;
	AudioRing ring_;
	RingSink sink_{ring_};
	int64_t frames_ = 0;
};

} // namespace tapeloop::test
