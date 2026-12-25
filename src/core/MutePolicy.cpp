// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "core/MutePolicy.hpp"

#include <cstddef>
#include <map>
#include <string_view>
#include <utility>

namespace tapeloop {

namespace {

// OBS has six tracks, but a source it has just created has the bits above them set too.
constexpr uint32_t kTrackBits = 0x3F;

} // namespace

bool soundsUnlessMuted(const WalkedSource &source) noexcept
{
	return source.input && source.audio && !source.composite && (source.mixers & kTrackBits) != 0 &&
	       !source.monitorOnly;
}

MuteSelection selectMutes(std::span<const WalkedSource> walk)
{
	std::vector<WalkedSource> met;
	std::map<std::string_view, size_t> places;
	for (const WalkedSource &source : walk) {
		if (source.uuid.empty()) {
			continue;
		}
		const auto [place, first] = places.try_emplace(source.uuid, met.size());
		if (first) {
			met.push_back(source);
		} else if (source.muted) {
			met[place->second].muted = true;
		}
	}

	MuteSelection selection;
	for (WalkedSource &source : met) {
		if (source.muted) {
			selection.alreadyMuted.push_back(std::move(source));
		} else if (soundsUnlessMuted(source)) {
			selection.toMute.push_back(std::move(source));
		}
	}
	return selection;
}

} // namespace tapeloop
