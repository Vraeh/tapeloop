// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

#include "core/AudioSlice.hpp"
#include "core/Clip.hpp"
#include "core/Gop.hpp"
#include "core/MediaTime.hpp"

#include <cstddef>
#include <memory>
#include <utility>
#include <vector>

namespace tapeloop {

// Why a GOP could not be read. A damaged one reads the same every time. One that was
// unavailable, because memory ran out or its file could not be opened or read just then,
// may well be read later.
enum class GopFailure { Damaged, Unavailable };

struct GopRead {
	// Null when it could not be read, and only then do the others mean anything.
	std::shared_ptr<const Gop> gop;
	GopFailure failure = GopFailure::Damaged;
	// For the log, in the source's own memory: valid until its next read. Never null.
	const char *reason = "";

	explicit operator bool() const noexcept { return gop != nullptr; }
};

// The GOPs of one source of a replay, in time order, as a decode planner plays them: their
// frames are known without reading them, and a GOP is read when decoding comes to it, so
// a long replay on disk is never all in memory.
class GopSource {
public:
	GopSource() = default;
	virtual ~GopSource() = default;

	GopSource(const GopSource &) = delete;
	GopSource &operator=(const GopSource &) = delete;
	GopSource(GopSource &&) = delete;
	GopSource &operator=(GopSource &&) = delete;

	virtual size_t gopCount() const noexcept = 0;
	virtual size_t packetCount(size_t gop) const noexcept = 0;
	// As Clip::locate: the frame on screen at t, clamped to the in and out points.
	virtual FrameLocation locate(Nanoseconds t) const noexcept = 0;
	// The times of the frames between the in and out points, sorted.
	virtual std::vector<Nanoseconds> frameTimes() const = 0;
	virtual GopRead read(size_t gop) noexcept = 0;
	// The audio heard in [from, to), none by default. Outside the clip a source may give some
	// or none, so the caller cuts the span to it.
	virtual AudioRead readAudio(Nanoseconds, Nanoseconds) noexcept { return {}; }
	// Whether it has audio, as far as is known without a read; yes is always a safe answer.
	virtual bool mayHaveAudio() noexcept { return true; }
	// Whether a read of the GOP needs no file. A planner that leaves files alone after
	// reads that failed asks before it holds one back; no is always a safe answer.
	virtual bool inMemory(size_t) const noexcept { return false; }
};

// The GOPs of a clip, which holds them all, and its audio.
class ClipGops final : public GopSource {
public:
	explicit ClipGops(Clip clip) : clip_(std::move(clip)) {}

	size_t gopCount() const noexcept override { return clip_.gops().size(); }
	size_t packetCount(size_t gop) const noexcept override { return clip_.gops()[gop]->packets().size(); }
	FrameLocation locate(Nanoseconds t) const noexcept override { return clip_.locate(t); }
	std::vector<Nanoseconds> frameTimes() const override { return clip_.frameTimes(); }
	GopRead read(size_t gop) noexcept override { return {clip_.gops()[gop]}; }
	AudioRead readAudio(Nanoseconds from, Nanoseconds to) noexcept override
	{
		return tapeloop::readAudio(clip_.audio(), from, to);
	}

private:
	Clip clip_;
};

} // namespace tapeloop
