// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "core/MutePolicy.hpp"

#include <algorithm>
#include <cstddef>
#include <map>
#include <new>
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

// The public inputs of a collection, to find again what was saved with a UUID and a name.
class SavedInputs {
public:
	explicit SavedInputs(std::span<const WalkedSource> sources)
	{
		for (const WalkedSource &source : sources) {
			if (source.uuid.empty()) {
				continue;
			}
			byUuid_.emplace(source.uuid, &source);
			if (!isPublicInput(source)) {
				continue;
			}
			const auto [place, first] = byName_.emplace(source.name, &source);
			if (!first) {
				place->second = nullptr;
			}
		}
	}

	// The one with the UUID or, when no source has it, the only one with the name. Null when
	// there is none.
	const WalkedSource *find(const std::string &uuid, const std::string &name) const
	{
		if (const auto found = byUuid_.find(uuid); found != byUuid_.end()) {
			return isPublicInput(*found->second) ? found->second : nullptr;
		}
		const auto named = byName_.find(name);
		return !name.empty() && named != byName_.end() ? named->second : nullptr;
	}

	bool hasName(const std::string &name) const { return byName_.contains(name); }

private:
	// Every source, of any kind.
	std::map<std::string_view, const WalkedSource *> byUuid_;
	// Null for a name that several have.
	std::map<std::string_view, const WalkedSource *> byName_;
};

} // namespace

bool soundsUnlessMuted(const WalkedSource &source) noexcept
{
	return source.input && source.audio && !source.composite && (source.mixers & kTrackBits) != 0 &&
	       !source.monitorOnly;
}

bool KeptSources::has(const WalkedSource &source) const noexcept
{
	return uuids.contains(source.uuid) || copies.contains(source.uuid) ||
	       (source.isPrivate && !source.name.empty() && names.contains(source.name));
}

KeptSources matchKeptSources(std::span<const KeptSource> list, std::span<const WalkedSource> sources)
{
	const SavedInputs inputs(sources);
	KeptSources kept;
	// A copy from before its source was renamed or removed has a name that is no longer in use.
	const auto keepOldName = [&](const std::string &name) {
		if (!name.empty() && !inputs.hasName(name)) {
			kept.names.insert(name);
		}
	};
	for (const KeptSource &entry : list) {
		if (!entry.uuid.empty()) {
			kept.uuids.insert(entry.uuid);
		}
		if (const WalkedSource *source = inputs.find(entry.uuid, entry.name)) {
			kept.uuids.insert(source->uuid);
			kept.names.insert(source->name);
		}
		keepOldName(entry.name);
		for (const std::string &name : entry.formerNames) {
			keepOldName(name);
		}
	}
	return kept;
}

MuteSelection selectMutes(std::span<const WalkedSource> walk, const KeptSources &kept)
{
	// MSVC's maps and sets allocate when they are made, and a replay without sound ends
	// with an empty walk each time.
	if (walk.empty()) {
		return {};
	}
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
		} else if (soundsUnlessMuted(source) && !kept.has(source)) {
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

void ProgramMute::start(std::span<const WalkedSource> walk, std::vector<KeptSource> &&list,
			std::vector<WalkedSource> &&sources)
{
	if (!airing_) {
		// None of this takes memory, so an airing always begins, and with its own list.
		airing_ = true;
		kept_.uuids.clear();
		kept_.names.clear();
		kept_.copies.clear();
		otherInputs_.clear();
		unmatched_.reset();
		if (!list.empty()) {
			unmatched_ = {.list = std::move(list), .sources = std::move(sources)};
		}
		// An airing that starts while the one before is given back goes on with what is
		// held, and so with what the user did to it.
		if (held_.empty()) {
			muted_.clear();
			users_.clear();
		}
	}
	mute(walk);
}

void ProgramMute::walkAgain(std::span<const WalkedSource> walk)
{
	if constexpr (ProgramMuteRules::kMuteLaterSources) {
		if (airing_) {
			mute(walk);
		} else {
			restore(walk);
		}
	}
}

void ProgramMute::mute(std::span<const WalkedSource> walk)
{
	matchList();
	lookAtKept(walk);
	const MuteSelection selection = selectMutes(walk, kept_);
	adoptCopies(selection.alreadyMuted);
	giveBackKept(selection.alreadyMuted);

	for (const WalkedSource &source : selection.toMute) {
		// A walk can come late, off air. Setting a mute can also call back into any of the
		// public functions, so what is held, the airing and what it keeps are looked up for
		// each source. An airing that began that way can have its list still to match.
		if (!airing_ || unmatched_) {
			return;
		}
		if (users_.contains(source.uuid) || kept_.has(source)) {
			continue;
		}
		const std::optional<SourceState> state = sources_.state(source.uuid);
		if (!state) {
			continue;
		}
		if (held_.contains(source.uuid) != state->muted) {
			// Held and heard, or muted since the walk: someone else did it.
			handToUser(source.uuid);
		} else if (!state->muted) {
			hold(source.uuid, state->name, source.isPrivate);
			sources_.setMuted(source.uuid, true);
		}
	}
}

void ProgramMute::matchList()
{
	if (unmatched_) {
		KeptSources kept = matchKeptSources(unmatched_->list, unmatched_->sources);
		noteOtherInputs(unmatched_->sources, kept);
		kept_ = std::move(kept);
		unmatched_.reset();
	}
}

void ProgramMute::noteOtherInputs(std::span<const WalkedSource> sources, const KeptSources &kept)
{
	for (const WalkedSource &source : sources) {
		if (isPublicInput(source) && !source.uuid.empty() && !kept.has(source)) {
			otherInputs_.insert(source.uuid);
		}
	}
}

// A copy of a source that was renamed during the airing has its new name, and another input
// can have taken the old one: a copy with a name that one of those has now is taken for a copy
// of that one. What was met before that is still a copy of the kept one.
void ProgramMute::lookAtKept(std::span<const WalkedSource> walk)
{
	if (kept_.uuids.empty() && kept_.names.empty()) {
		return;
	}
	noteOtherInputs(walk, kept_);
	for (const std::string &uuid : otherInputs_) {
		if (const std::optional<SourceState> state = sources_.state(uuid)) {
			kept_.names.erase(state->name);
		}
	}
	for (const std::string &uuid : kept_.uuids) {
		if (std::optional<SourceState> state = sources_.state(uuid)) {
			kept_.names.insert(std::move(state->name));
		}
	}
	for (const WalkedSource &source : walk) {
		if (source.isPrivate && kept_.has(source)) {
			kept_.copies.insert(source.uuid);
		}
	}
}

// OBS copies the mute with the source, and studio mode puts private copies on the program.
// Left to the user, a copy of a source muted here would stay silent.
void ProgramMute::adoptCopies(std::span<const WalkedSource> alreadyMuted)
{
	if (alreadyMuted.empty() && muted_.empty()) {
		return;
	}
	// Of the sources muted here that are held still or heard again. One that is muted and
	// not held was muted by the user, and a copy of it has their mute.
	std::set<std::string_view> names;
	for (auto &[uuid, source] : muted_) {
		if (source.isPrivate) {
			continue;
		}
		const std::optional<SourceState> state = sources_.state(uuid);
		// Without a name there is nothing to tell a copy by.
		if (state && !state->name.empty()) {
			source.names.insert(state->name);
		}
		if (held_.contains(uuid) || (state && !state->muted)) {
			names.insert(source.names.begin(), source.names.end());
		}
	}

	for (const WalkedSource &source : alreadyMuted) {
		if (held_.contains(source.uuid) || users_.contains(source.uuid)) {
			continue;
		}
		if (source.isPrivate && names.contains(source.name)) {
			hold(source.uuid, source.name, true);
		} else {
			users_.insert(source.uuid);
		}
	}
}

// An airing that starts while the one before is given back can find muted what it keeps, and
// so can a walk that meets a copy made back then.
void ProgramMute::giveBackKept(std::span<const WalkedSource> alreadyMuted)
{
	for (const WalkedSource &source : alreadyMuted) {
		if (!kept_.has(source) || !held_.contains(source.uuid)) {
			continue;
		}
		// One that is gone stays held, for when it comes back.
		if (const std::optional<SourceState> state = sources_.state(source.uuid)) {
			giveBack(held_.extract(source.uuid), *state);
		}
	}
}

void ProgramMute::hold(const std::string &uuid, const std::string &name, bool isPrivate)
{
	// Merging moves nodes and takes no memory, so it all happens or none of it does.
	std::set<std::string> held{uuid};
	std::set<std::string> names;
	if (!isPrivate && !name.empty()) {
		names.insert(name);
	}
	MutedSource &source = muted_[uuid];
	source.isPrivate = isPrivate;
	source.setSince.reset();
	source.names.merge(names);
	held_.merge(held);
}

void ProgramMute::handToUser(const std::string &uuid)
{
	// Moving the node takes no memory, so a source the user has just muted cannot stay held.
	if (auto held = held_.extract(uuid)) {
		users_.insert(std::move(held));
	} else {
		users_.insert(uuid);
	}
}

void ProgramMute::changedOutside(const std::string &uuid, bool muted)
{
	const auto found = muted_.find(uuid);
	if (found == muted_.end()) {
		handToUser(uuid);
		return;
	}

	std::optional<bool> &setSince = found->second.setSince;
	if (setSince) {
		const std::optional<SourceState> state = sources_.state(uuid);
		if (state && state->muted != *setSince) {
			// They changed it after that, and what they set last is in place.
			setSince.reset();
		} else if (state && state->muted != muted) {
			// It was given back over their change, or this undoes the one put back here.
			handToUser(uuid);
			setSince = muted;
			sources_.setMuted(uuid, muted);
			return;
		}
	} else if (!muted && (airing_ || held_.contains(uuid))) {
		// A mute set here can have overwritten theirs. An earlier notice, of a mute that
		// this one undid, can have handed the source over. One that is gone would come
		// back as it went, and that is looked at then.
		const std::optional<SourceState> state = sources_.state(uuid);
		if (!state || state->muted) {
			held_.insert(users_.extract(uuid));
			if (held_.contains(uuid)) {
				return;
			}
		}
	}
	handToUser(uuid);
}

bool ProgramMute::restore(std::span<const WalkedSource> walk)
{
	airing_ = false;
	try {
		adoptCopies(selectMutes(walk, kept_).alreadyMuted);
	} catch (const std::bad_alloc &) {
		// Without memory to look for copies, the rest is given back all the same.
		giveBack();
		return mutesInFile_;
	}
	giveBack();
	return mutesInFile_;
}

void ProgramMute::giveBack()
{
	// Giving a source back can also call back in: hand back another, restore the rest, or
	// start the next airing, which keeps what is still held.
	while (!airing_ && !held_.empty()) {
		std::set<std::string>::node_type held = held_.extract(held_.begin());
		if (const std::optional<SourceState> state = sources_.state(held.value())) {
			giveBack(std::move(held), *state);
		}
	}
}

void ProgramMute::giveBack(std::set<std::string>::node_type held, const SourceState &state)
{
	if (state.muted) {
		muted_.at(held.value()).setSince = false;
		sources_.setMuted(held.value(), false);
	}
}

bool ProgramMute::load(std::span<const MuteJournalEntry> saved, std::span<const WalkedSource> sources)
{
	// What follows can run out of memory, and until it is done nothing else changes.
	mutesInFile_ = mutesInFile_ || !saved.empty();

	const SavedInputs inputs(sources);
	std::map<std::string, MutedSource> muted;
	std::set<std::string> held;
	const std::vector<MuteJournalEntry> journal = decodeMuteJournal(saved);
	for (const MuteJournalEntry &entry : journal) {
		const WalkedSource *source = inputs.find(entry.uuid, entry.name);
		if (source && source->muted) {
			std::set<std::string> &names = muted[source->uuid].names;
			if (!source->name.empty()) {
				names.insert(source->name);
			}
			held.insert(source->uuid);
		}
	}

	// Held as if this run had muted them, they are given back with the same care.
	airing_ = false;
	muted_.swap(muted);
	held_.swap(held);
	users_.clear();
	mutesInFile_ = !journal.empty();
	giveBack();
	return mutesInFile_;
}

void ProgramMute::forget() noexcept
{
	airing_ = false;
	muted_.clear();
	held_.clear();
	users_.clear();
	mutesInFile_ = false;
}

std::vector<MuteJournalEntry> ProgramMute::journal() const
{
	std::vector<MuteJournalEntry> entries;
	for (const std::string &uuid : held_) {
		if (!muted_.at(uuid).isPrivate) {
			std::optional<SourceState> state = sources_.state(uuid);
			entries.push_back({.uuid = uuid, .name = state ? std::move(state->name) : std::string()});
		}
	}
	return entries;
}

void ProgramMute::saved()
{
	mutesInFile_ = std::any_of(held_.begin(), held_.end(),
				   [&](const std::string &uuid) { return !muted_.at(uuid).isPrivate; });
}

} // namespace tapeloop
