// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

#include "core/MediaTime.hpp"
#include "core/ReplaySize.hpp"

#include <chrono>
#include <cstdint>
#include <optional>

namespace tapeloop {

// The bytes of video memory libobs takes for a capture's view and for handing its pictures
// to the encoder, on Direct3D 11, the most of any setup. An encoder that takes textures
// has libobs create a queue of them; unless told, the view is taken to need it. The
// encoder's own surfaces are not in it.
uint64_t viewMemoryCost(FrameSize source, FrameSize output, bool encoderTextures = true) noexcept;

// Rehearse: create the same textures and let go of them first, and start only if that
// works, because libobs loses memory for good each time a view fails.
enum class ViewStart { Start, Rehearse, Wait };

// LowMemory: the room reported is too small. Failed: this source has failed and not started
// since, or another one failed a short while ago.
enum class ViewDoubt { None, LowMemory, Failed };

// A view that failed after its rehearsal passed is told apart, since rehearsing does not
// keep that source from losing memory.
enum class ViewFailure { Rehearsal, PlainView, RehearsedView };

struct ViewRequest {
	uint64_t cost = 0;
	// The cost of the source's own view when it has just stopped to make way for this one,
	// since the room may not show it yet. Zero in every later request.
	uint64_t replaced = 0;
	// The cost of the last view that ran for the source since its buffer started; zero when
	// none did. One that costs no more is not refused, or a source that grew for a moment
	// would stay out for as long as others hold the memory.
	uint64_t ran = 0;
	// The video memory OBS can still take; empty when nothing reports it.
	std::optional<uint64_t> room;
	Nanoseconds now{0};
};

struct ViewAnswer {
	ViewStart start = ViewStart::Start;
	ViewDoubt doubt = ViewDoubt::None;
	// Only for Wait: the earliest time worth asking again. Empty when the source waits for
	// the user: only a start of the buffers or a new history brings it back.
	std::optional<Nanoseconds> until;
};

// What the gate remembers of one source. It lives and dies with whatever holds the source.
class ViewHistory {
public:
	void viewStarted() noexcept { *this = {}; }
	// The buffers start, by the user or with the outputs. The source is tried at once, but
	// still with a rehearsal if it had failed.
	void buffersStarted() noexcept
	{
		failure_.reset();
		rehearsedViews_ = 0;
	}

private:
	friend class ViewMemoryGate;

	struct Failure {
		uint64_t cost = 0;
		Nanoseconds at{0};
		Nanoseconds delay{0};
		// What was reported before the try that failed.
		std::optional<uint64_t> room;
	};

	std::optional<Failure> failure_;
	// Of any size: a source that changes size all the time would lose memory without end.
	int rehearsedViews_ = 0;
	bool failedLast_ = false;
};

// Decides when a source may create its view, from the video memory there is room for and
// from the views that failed. A failure holds back only its own source: the others are
// rehearsed for a while, which loses nothing if they fail too. One gate serves every source.
// It is asked only before a start, and never stops a view. Used from one thread.
class ViewMemoryGate {
public:
	// Left free next to a new view, for the pictures of a decoder and an encoder.
	static constexpr uint64_t kReserve = uint64_t{128} << 20;
	// A view of up to this, or of what the source ran with, is never refused for low memory
	// alone: Windows moves memory out before it fails, and slow replays are better than none.
	static constexpr uint64_t kFloor = uint64_t{96} << 20;
	// The time between two looks at the room while a source waits for it.
	static constexpr Nanoseconds kRecheck = std::chrono::seconds(10);
	// The wait after a failure, doubled by each one that follows up to the longest. A view
	// of another size waits only the first.
	static constexpr Nanoseconds kFirstRetry = std::chrono::seconds(10);
	static constexpr Nanoseconds kLongestRetry = std::chrono::minutes(5);
	// How long every start is rehearsed after any source failed.
	static constexpr Nanoseconds kRehearseFor = std::chrono::minutes(5);
	// The views in a row that may fail after a good rehearsal before their source is left
	// to the user. Each one loses memory for good.
	static constexpr int kRehearsedViews = 3;

	ViewAnswer ask(const ViewHistory &source, const ViewRequest &request) const noexcept;
	// For the request that was let in.
	void failed(ViewHistory &source, const ViewRequest &request, ViewFailure failure) noexcept;

private:
	// Until when the source's own failure makes it wait; empty when it no longer does.
	static std::optional<Nanoseconds> heldBackUntil(const ViewHistory::Failure &failure,
							const ViewRequest &request) noexcept;

	std::optional<Nanoseconds> lastFailure_;
};

} // namespace tapeloop
