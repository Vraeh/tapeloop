// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

#include <chrono>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace tapeloop {

// The moments of a replay on air when the program's sound changes: the way in from live
// starts, and the way back to live starts.
enum class AirMoment { WayInStarts, WayBackStarts };

// How the program is muted while a replay plays its own sound.
struct ProgramMuteRules {
	static constexpr AirMoment kMuteAt = AirMoment::WayInStarts;
	static constexpr AirMoment kRestoreAt = AirMoment::WayBackStarts;
	// A hard cut both ways.
	static constexpr std::chrono::milliseconds kFade{0};
	// What goes live on the program during the replay is muted too.
	static constexpr bool kMuteLaterSources = true;
	// So is a source that the replay's own composition also shows, which silences it there:
	// OBS has one mute per source.
	static constexpr bool kMuteSharedSources = true;
};

// A source met in a walk of what the program mixes, as it was then.
struct WalkedSource {
	std::string uuid;
	std::string name;
	// OBS does not save private sources with the scene collection.
	bool isPrivate = false;
	// An input, as opposed to a scene or a transition.
	bool input = false;
	// OBS_SOURCE_AUDIO and OBS_SOURCE_COMPOSITE.
	bool audio = false;
	bool composite = false;
	// The tracks it is on, as OBS's mixer bits.
	uint32_t mixers = 0;
	bool monitorOnly = false;
	bool muted = false;

	bool operator==(const WalkedSource &) const = default;
};

// Whether the source would sound in the program by itself if it were not muted. Scenes and
// transitions only pass on the sound of others.
bool soundsUnlessMuted(const WalkedSource &source) noexcept;

// What one walk found, each source once and in the order it was first met.
struct MuteSelection {
	// Private ones are among them: they are muted and given back like the rest, but have
	// no place in a journal that is saved.
	std::vector<WalkedSource> toMute;
	// Every source found muted, whether or not it would sound.
	std::vector<WalkedSource> alreadyMuted;
};

// A source can be met more than once, and its mute can change on another thread between
// two meetings: found muted in any of them, it counts as already muted. A source without a
// UUID could not be found again to give it back, so it is left out.
MuteSelection selectMutes(std::span<const WalkedSource> walk);

} // namespace tapeloop
