// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

#include "core/Playhead.hpp"
#include "core/ReplaySequence.hpp"

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace tapeloop {

enum class AirPhase { Live, Intro, Source, Outro };

enum class AirRefusal {
	None,
	ChannelBusy,
	Unreadable,
	Damaged,
	// Nothing to play, or none of its shown sources could be loaded.
	CannotPlay,
	AlreadyOnAir,
	// Its index is still being read from disk.
	NotReady,
};

struct AirConfig {
	bool intro = false;
	bool outro = false;
};

// Only decides: the caller plays each part and reports its end with the token of that
// part, so that a late report for a part already replaced changes nothing.
//
// Changes to the list while a replay plays act on what has not played yet, but hiding or
// removing the source on air ends it at once. A source shown above it waits for the next
// replay.
class ReplayPlayerState {
public:
	explicit ReplayPlayerState(AirConfig config = {}) : config_(config) {}

	const ReplaySequence &sequence() const noexcept { return sequence_; }
	void setEntries(std::vector<SequenceEntry> entries);
	bool move(size_t from, size_t to) noexcept;
	bool setShown(std::string_view sourceKey, bool shown) noexcept;
	// Applies to the next replay put on air.
	void setConfig(AirConfig config) noexcept { config_ = config; }

	// False while another replay is on air or when no shown source has a clip.
	bool start(std::vector<std::string> sources);
	// Allocates nothing, so that a part that is over never stays on air for lack of
	// memory.
	void ended(uint64_t token) noexcept;
	// Through the outro, unless that is on air already.
	void cutShort() noexcept;

	AirPhase phase() const noexcept { return phase_; }
	std::string_view source() const noexcept
	{
		return phase_ == AirPhase::Source ? std::string_view(available_[source_]) : std::string_view();
	}
	// For the caller to have it ready while the intro plays.
	std::string_view afterIntro() const noexcept;
	// Changes every time a part goes on air or the replay goes back to live.
	uint64_t token() const noexcept { return token_; }
	// In thousandths of real time, always positive: the direction is the player's.
	// Every replay starts at 1000.
	int32_t rate() const noexcept { return rate_; }
	// False for a rate outside the Playhead's default limits.
	bool setRate(int32_t rate) noexcept;
	static constexpr int32_t kMinRate = PlayheadConfig{}.minRate;
	static constexpr int32_t kMaxRate = PlayheadConfig{}.maxRate;

private:
	void advance(size_t from) noexcept;
	void enterSource(size_t entry) noexcept;
	void enter(AirPhase phase) noexcept;

	AirConfig config_;
	// As the replay on air started, since setConfig applies to the next.
	AirConfig airing_;
	ReplaySequence sequence_;
	// Sorted.
	std::vector<std::string> available_;
	AirPhase phase_ = AirPhase::Live;
	// Index into available_.
	size_t source_ = 0;
	uint64_t token_ = 0;
	int32_t rate_ = 1000;
};

} // namespace tapeloop
