// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

#include "core/MediaTime.hpp"
#include "core/ReplaySize.hpp"

#include <chrono>
#include <cstdint>
#include <optional>

namespace tapeloop {

// Bytes of video memory libobs takes for a capture's view, on Direct3D 11, the most of
// any setup. An encoder that takes textures has libobs create a queue of them. The
// encoder's own surfaces are not in it.
uint64_t viewMemoryCost(FrameSize source, FrameSize output, bool encoderTextures = true) noexcept;

// Rehearse: create the same textures first and let go of them, because libobs loses
// memory for good each time a view fails.
enum class ViewStart { Start, Rehearse, Wait };

// Failed: this source, or another one a short while ago.
enum class ViewDoubt { None, LowMemory, Failed };

// Rehearsing does not keep a source that fails as RehearsedView from losing memory.
enum class ViewFailure { Rehearsal, PlainView, RehearsedView };

struct ViewRequest {
	uint64_t cost = 0;
	// The cost of the view that has just stopped to make way for this one, since the
	// room may not show it yet. Zero in every later request.
	uint64_t replaced = 0;
	// The cost of the last view that ran. One that costs no more is not refused, or a
	// source that grew for a moment would stay out for as long as others hold the
	// memory.
	uint64_t ran = 0;
	// What OBS can still take; empty when nothing reports it.
	std::optional<uint64_t> room;
	Nanoseconds now{0};
};

struct ViewAnswer {
	ViewStart start = ViewStart::Start;
	ViewDoubt doubt = ViewDoubt::None;
	// Only for Wait. Empty when only a start of the buffers brings the source back.
	std::optional<Nanoseconds> until;
};

// Of one source.
class ViewHistory {
public:
	void viewStarted() noexcept { *this = {}; }
	// Tried at once, but still with a rehearsal if it had failed.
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
		std::optional<uint64_t> room;
	};

	std::optional<Failure> failure_;
	// Of any size: a source that changes size all the time would lose memory without end.
	int rehearsedViews_ = 0;
	bool failedLast_ = false;
};

// A failure holds back only its own source; the others are rehearsed for a while, which
// loses nothing if they fail too. It never stops a view that runs. Used from one thread.
class ViewMemoryGate {
public:
	// Left free next to a new view, for the pictures of a decoder and an encoder.
	static constexpr uint64_t kReserve = uint64_t{128} << 20;
	// A view of up to this, or of what the source ran with, is never refused for low memory
	// alone: Windows moves memory out before it fails, and slow replays are better than none.
	static constexpr uint64_t kFloor = uint64_t{96} << 20;
	// Between two looks at the room.
	static constexpr Nanoseconds kRecheck = std::chrono::seconds(10);
	// Doubled by each failure that follows, up to the longest.
	static constexpr Nanoseconds kFirstRetry = std::chrono::seconds(10);
	static constexpr Nanoseconds kLongestRetry = std::chrono::minutes(5);
	static constexpr Nanoseconds kRehearseFor = std::chrono::minutes(5);
	// Views in a row that may fail after a good rehearsal, as each one loses memory
	// for good.
	static constexpr int kRehearsedViews = 3;

	ViewAnswer ask(const ViewHistory &source, const ViewRequest &request) const noexcept;
	void failed(ViewHistory &source, const ViewRequest &request, ViewFailure failure) noexcept;

private:
	static std::optional<Nanoseconds> heldBackUntil(const ViewHistory::Failure &failure,
							const ViewRequest &request) noexcept;

	std::optional<Nanoseconds> lastFailure_;
};

} // namespace tapeloop
