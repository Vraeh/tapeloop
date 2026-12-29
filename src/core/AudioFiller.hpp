// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

#include "core/AudioDecoder.hpp"
#include "core/AudioSlice.hpp"
#include "core/AudioTimeline.hpp"
#include "core/AudioWindow.hpp"
#include "core/CapturedAudio.hpp"
#include "core/DecodePlanner.hpp"
#include "core/GopSource.hpp"
#include "core/MediaTime.hpp"

#include <chrono>
#include <cstdint>
#include <optional>

namespace tapeloop {

struct AudioFillerConfig {
	// How far past the playhead the window reaches. It is filled a piece at a time, so up to a
	// piece less than this is ready, which has to be what a tick needs.
	Nanoseconds ahead = std::chrono::seconds(1);
	// What paces the reads of audio that was unavailable, as in DecodePlannerConfig.
	Nanoseconds (*clock)() noexcept = steadyTime;
};

// What a piece of work came to.
struct AudioFill {
	enum class Again {
		// There can be more to do.
		Now,
		// There is nothing to do where the last tick was.
		AfterTick,
		// The audio there is left alone until `at`. A tick elsewhere can come first.
		At,
		// The clip has no audio that can play.
		Never,
	};

	enum class Problem {
		None,
		// These two are tried again.
		Unavailable,
		OutOfMemory,
		// The piece is silent where it could not be read or decoded.
		Damaged,
		Unsupported,
	};

	Again again = Again::Now;
	Nanoseconds at{0};
	Problem problem = Problem::None;
	// Why, for the log. Valid until the next read of the source. Never null.
	const char *reason = "";
};

// Fills an AudioWindow with the audio of one clip around the playhead: reads it from the
// source, decodes it and keeps what falls on each frame. It does so a piece at a time, for a
// thread that has pictures to decode in between, and only when the timeline could play what
// it decodes, so an airing without audio reads nothing. A paused clip is filled, to sound as
// soon as it plays.
//
// Audio that is damaged is silent. What is unavailable is not covered until a read of it
// works, and is tried again as a DecodePlanner does with a GOP.
//
// The window has the first format found in the clip, looking from the playhead on. Audio in
// another one is silent.
//
// For the ticks of a clip in reverse, which are mirrored, it gives the window what it would
// give it forwards, from the last frame to the first. Audio only decodes forwards, so each
// piece is first put together in a window of its own with a little of the audio around it, for
// the fades that reach into the piece.
//
// Used from one thread, the one that fills the window. The windows, the source and the decoder
// must outlive it.
class AudioFiller {
public:
	// The most audio that one piece of work decodes.
	static constexpr Nanoseconds kPiece = std::chrono::milliseconds(200);

	// Whether a filler would do something after this tick, for who has to wake it: something the
	// tick needs is missing, which the lack of a provider says, or a piece fits. `covered` and
	// the provider are those of the tick's reading.
	static bool hasWork(const AudioTick &tick, FrameRange covered, Nanoseconds ahead) noexcept;

	// `shown` is the number that the ticks give the clip. `turned` is where the pieces of a clip
	// in reverse are put together. It takes no memory before the first one.
	AudioFiller(AudioWindow &window, AudioWindow &turned, GopSource &source, AudioDecoder &decoder, uint64_t shown,
		    AudioFillerConfig config = {}) noexcept;
	~AudioFiller() = default;

	AudioFiller(const AudioFiller &) = delete;
	AudioFiller &operator=(const AudioFiller &) = delete;
	AudioFiller(AudioFiller &&) = delete;
	AudioFiller &operator=(AudioFiller &&) = delete;

	// Reads the source and uses the decoder once at most. Only a piece in reverse with audio in
	// another format right after it is read twice.
	AudioFill work() noexcept;

private:
	struct Span {
		Nanoseconds from{0};
		Nanoseconds to{0};
	};

	// The last read that is to be tried again.
	struct Failure {
		Span span;
		Nanoseconds retryAt{0};
		// For any other audio.
		Nanoseconds othersAt{0};
	};

	// Where the search for a format is. It goes from the playhead to the end of the clip, and
	// then from its start to where it began, all of them mirrored in reverse.
	struct Search {
		bool reversed = false;
		Nanoseconds began{0};
		Nanoseconds next{0};
		bool wrapped = false;

		bool hasBeen(Nanoseconds place) const noexcept;
	};

	AudioFill findFormat(const AudioTick &tick) noexcept;
	AudioFill fillPiece(const AudioTick &tick) noexcept;
	void giveTurned(FrameRange piece, int64_t clipFrames) noexcept;
	std::optional<AudioFill> paused(const Span &span, Nanoseconds now) const noexcept;
	AudioFill retryLater(const Span &span, Nanoseconds before, AudioFill::Problem problem,
			     const char *reason) noexcept;

	AudioWindow &window_;
	AudioWindow &turned_;
	GopSource &source_;
	AudioDecoder &decoder_;
	const uint64_t shown_;
	const AudioFillerConfig config_;

	// Of the window, once it is found.
	std::optional<AudioFormat> format_;
	std::optional<Search> search_;
	bool withoutAudio_ = false;
	std::optional<Failure> failure_;
};

} // namespace tapeloop
