// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "core/MutePolicy.hpp"

#include <algorithm>
#include <cstddef>
#include <map>
#include <optional>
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

void ProgramMute::start(std::span<const WalkedSource> walk)
{
	if (!airing_) {
		airing_ = true;
		users_.clear();
	}
	mute(walk);
}

void ProgramMute::walkAgain(std::span<const WalkedSource> walk)
{
	if (ProgramMuteRules::kMuteLaterSources) {
		mute(walk);
	}
}

void ProgramMute::mute(std::span<const WalkedSource> walk)
{
	const MuteSelection selection = selectMutes(walk);

	for (const WalkedSource &source : selection.alreadyMuted) {
		if (held_.contains(source.uuid) || users_.contains(source.uuid)) {
			continue;
		}
		// OBS copies the mute with the source, and studio mode puts private copies on the
		// program. Left to the user, a copy of a source held here would stay silent.
		if (source.isPrivate && holdsPublicNamed(source.name)) {
			held_.emplace(source.uuid, HeldSource{.name = source.name, .isPrivate = true});
		} else {
			users_.insert(source.uuid);
		}
	}

	for (const WalkedSource &source : selection.toMute) {
		// A walk can come late, off air. Setting a mute can also call back into any of the
		// public functions, so what is held and the airing are looked up for each source.
		if (!airing_) {
			return;
		}
		if (users_.contains(source.uuid)) {
			continue;
		}
		const std::optional<bool> muted = sources_.muted(source.uuid);
		if (!muted) {
			continue;
		}
		if (held_.contains(source.uuid) != *muted) {
			// Held and heard, or muted since the walk: someone else did it.
			changedOutside(source.uuid);
		} else if (!*muted) {
			held_.emplace(source.uuid, HeldSource{.name = source.name, .isPrivate = source.isPrivate});
			sources_.setMuted(source.uuid, true);
		}
	}
}

void ProgramMute::changedOutside(const std::string &uuid)
{
	if (airing_) {
		users_.insert(uuid);
	}
	held_.erase(uuid);
}

bool ProgramMute::restore()
{
	airing_ = false;
	// Giving a source back can also call back in: hand back another, restore the rest, or
	// start the next airing, which keeps what is still held.
	while (!airing_ && !held_.empty()) {
		const auto source = held_.extract(held_.begin());
		if (sources_.muted(source.key()).value_or(false)) {
			sources_.setMuted(source.key(), false);
		}
	}
	return mutesInFile_;
}

std::vector<MuteJournalEntry> ProgramMute::journal() const
{
	std::vector<MuteJournalEntry> entries;
	for (const auto &[uuid, source] : held_) {
		if (!source.isPrivate) {
			entries.push_back({.uuid = uuid, .name = source.name});
		}
	}
	return entries;
}

void ProgramMute::saved()
{
	mutesInFile_ = !journal().empty();
}

bool ProgramMute::holdsPublicNamed(std::string_view name) const
{
	// Plugins make private sources without a name, which says nothing of where they come from.
	return !name.empty() && std::any_of(held_.begin(), held_.end(), [name](const auto &held) {
		return !held.second.isPrivate && held.second.name == name;
	});
}

} // namespace tapeloop
