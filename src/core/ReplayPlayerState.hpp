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

// Why a replay did not go on air, for what the user can act on.
enum class AirRefusal {
	None,
	ChannelBusy,
	Unreadable,
	Damaged,
	// None of its shown sources has anything to play, or none could be loaded, which with
	// an intro shows only once that is over.
	CannotPlay,
	// Another press while a replay is on air.
	AlreadyOnAir,
	// Its index is still being read from disk.
	NotReady,
};

// Why a replay on air does not play the audio asked for, or not all of it.
enum class AirSilence {
	None,
	NoAudioSource,
	NotInReplay,
	TurnedOff,
	SceneMode,
	Unsupported,
	UnplayablePart,
};

struct AirConfig {
	bool intro = false;
	bool outro = false;
};

// One replay on air: its intro, then every shown source it has a clip of, in list order,
// then its outro, then back to live. It only decides: the caller plays each part and
// reports when it ends, passing back the token of that part, so that a late report for a
// part already replaced changes nothing.
//
// Reordering, showing and hiding while a replay plays act on what has not played yet:
// the source after the one playing is the next shown one below it in the list when it
// ends. Hiding or removing the source playing ends it at once, and the next one counts
// from where it is, or, when it is gone, from the first source that followed it. A source
// shown above the one playing waits for the next replay.
class ReplayPlayerState {
public:
	explicit ReplayPlayerState(AirConfig config = {}) : config_(config) {}

	const ReplaySequence &sequence() const noexcept { return sequence_; }
	void setEntries(std::vector<SequenceEntry> entries);
	bool move(size_t from, size_t to) noexcept;
	bool setShown(std::string_view sourceKey, bool shown) noexcept;
	// Applies to the next replay put on air.
	void setConfig(AirConfig config) noexcept { config_ = config; }

	// Puts a replay with clips of these sources on air, from its intro or else its first
	// shown source with a clip, at real time. False, staying live, while another replay
	// is on air or when no shown source has a clip.
	bool start(std::vector<std::string> sources);
	// The part with this token ended. Any other token is ignored. Allocates nothing, so
	// that a part that is over never stays on air for lack of memory.
	void ended(uint64_t token) noexcept;
	// Takes the replay off air early: through the outro when there is one and it is not
	// on air yet, otherwise straight back to live.
	void cutShort() noexcept;

	AirPhase phase() const noexcept { return phase_; }
	// The source on air during the Source phase, empty otherwise.
	std::string_view source() const noexcept
	{
		return phase_ == AirPhase::Source ? std::string_view(available_[source_]) : std::string_view();
	}
	// The source that goes on air should the intro end now, for the caller to have it ready.
	// Empty outside the Intro phase, and while the list shows none the replay has a clip of.
	std::string_view afterIntro() const noexcept;
	// Changes every time a part goes on air or the replay goes back to live.
	uint64_t token() const noexcept { return token_; }
	// The rate the sources play at, in thousandths of real time as the Playhead keeps
	// it, and positive: the direction is the player's. Each replay starts at real time,
	// and the rate chosen stays for the next source.
	int32_t rate() const noexcept { return rate_; }
	// False, changing nothing, for a rate outside the Playhead's default limits.
	bool setRate(int32_t rate) noexcept;
	static constexpr int32_t kMinRate = PlayheadConfig{}.minRate;
	static constexpr int32_t kMaxRate = PlayheadConfig{}.maxRate;

private:
	// Puts on air the first shown source at or after `from`, or else what follows the
	// sources.
	void advance(size_t from) noexcept;
	// Of an entry of the list, which the replay on air has a clip of.
	void enterSource(size_t entry) noexcept;
	void enter(AirPhase phase) noexcept;

	AirConfig config_;
	// The configuration the replay on air started with.
	AirConfig airing_;
	ReplaySequence sequence_;
	// Sorted keys of the sources the replay on air has clips of.
	std::vector<std::string> available_;
	AirPhase phase_ = AirPhase::Live;
	// The source on air during the Source phase, in available_.
	size_t source_ = 0;
	uint64_t token_ = 0;
	int32_t rate_ = 1000;
};

} // namespace tapeloop
