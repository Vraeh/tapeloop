// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "core/MutePolicy.hpp"

#include <algorithm>
#include <cstddef>
#include <map>
#include <optional>
#include <set>
#include <string_view>
#include <utility>

namespace tapeloop {

namespace {

// OBS has six tracks, but a source it has just created has the bits above them set too.
constexpr uint32_t kTrackBits = 0x3F;

// What a journal can name: only inputs are muted, and OBS does not save private sources.
bool isPublicInput(const WalkedSource &source) noexcept
{
	return !source.isPrivate && source.input;
}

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

std::vector<MuteJournalEntry> decodeMuteJournal(std::span<const MuteJournalEntry> saved)
{
	std::vector<MuteJournalEntry> journal;
	std::map<std::string_view, size_t> places;
	std::set<std::string_view> namesAlone;
	for (const MuteJournalEntry &entry : saved) {
		if (entry.uuid.empty()) {
			if (!entry.name.empty() && namesAlone.insert(entry.name).second) {
				journal.push_back(entry);
			}
			continue;
		}
		const auto [place, first] = places.try_emplace(entry.uuid, journal.size());
		if (first) {
			journal.push_back(entry);
		} else if (journal[place->second].name.empty()) {
			journal[place->second].name = entry.name;
		}
	}
	return journal;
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

	const std::set<std::string_view> heldNames = namesOfHeld();
	for (const WalkedSource &source : selection.alreadyMuted) {
		if (held_.contains(source.uuid) || users_.contains(source.uuid)) {
			continue;
		}
		// OBS copies the mute with the source, and studio mode puts private copies on the
		// program. Left to the user, a copy of a source held here would stay silent.
		if (source.isPrivate && heldNames.contains(source.name)) {
			hold(source.uuid, source.name, true);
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
		const std::optional<SourceState> state = sources_.state(source.uuid);
		if (!state) {
			continue;
		}
		if (held_.contains(source.uuid) != state->muted) {
			// Held and heard, or muted since the walk: someone else did it.
			changedOutside(source.uuid);
		} else if (!state->muted) {
			hold(source.uuid, state->name, source.isPrivate);
			sources_.setMuted(source.uuid, true);
		}
	}
}

void ProgramMute::hold(const std::string &uuid, const std::string &name, bool isPrivate)
{
	HeldSource &source = held_[uuid];
	source.isPrivate = isPrivate;
	if (!isPrivate && !name.empty()) {
		source.names.insert(name);
	}
}

// The names that a copy of a source held here can have.
std::set<std::string_view> ProgramMute::namesOfHeld()
{
	std::set<std::string_view> names;
	for (auto &[uuid, source] : held_) {
		if (source.isPrivate) {
			continue;
		}
		const std::optional<SourceState> state = sources_.state(uuid);
		// Plugins make private sources without a name, which says nothing of where they
		// come from.
		if (state && !state->name.empty()) {
			source.names.insert(state->name);
		}
		names.insert(source.names.begin(), source.names.end());
	}
	return names;
}

void ProgramMute::changedOutside(const std::string &uuid)
{
	// Also while the program is given back: a late walk could take a copy the user has just
	// muted for one that inherited it.
	if (airing_ || !held_.empty()) {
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
		const std::optional<SourceState> state = sources_.state(source.key());
		if (state && state->muted) {
			sources_.setMuted(source.key(), false);
		}
	}
	return mutesInFile_;
}

bool ProgramMute::load(std::span<const MuteJournalEntry> saved, std::span<const WalkedSource> sources)
{
	held_.clear();
	users_.clear();

	std::map<std::string_view, const WalkedSource *> byUuid;
	// Null for a name that several have.
	std::map<std::string_view, const WalkedSource *> byName;
	for (const WalkedSource &source : sources) {
		if (source.uuid.empty()) {
			continue;
		}
		byUuid.emplace(source.uuid, &source);
		if (!isPublicInput(source)) {
			continue;
		}
		const auto [place, first] = byName.emplace(source.name, &source);
		if (!first) {
			place->second = nullptr;
		}
	}

	const std::vector<MuteJournalEntry> journal = decodeMuteJournal(saved);
	mutesInFile_ = !journal.empty();
	for (const MuteJournalEntry &entry : journal) {
		const WalkedSource *source = nullptr;
		if (const auto found = byUuid.find(entry.uuid); found != byUuid.end()) {
			source = found->second;
		} else if (const auto named = byName.find(entry.name); !entry.name.empty() && named != byName.end()) {
			source = named->second;
		}
		if (source && isPublicInput(*source) && source->muted) {
			hold(source->uuid, source->name, false);
		}
	}
	// Held as if this run had muted them, they are given back with the same care.
	return restore();
}

std::vector<MuteJournalEntry> ProgramMute::journal() const
{
	std::vector<MuteJournalEntry> entries;
	for (const auto &[uuid, source] : held_) {
		if (!source.isPrivate) {
			std::optional<SourceState> state = sources_.state(uuid);
			entries.push_back({.uuid = uuid, .name = state ? std::move(state->name) : std::string()});
		}
	}
	return entries;
}

void ProgramMute::saved()
{
	mutesInFile_ = std::any_of(held_.begin(), held_.end(), [](const auto &held) { return !held.second.isPrivate; });
}

} // namespace tapeloop
