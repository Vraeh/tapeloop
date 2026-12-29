// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "core/MutePolicy.hpp"

#include <algorithm>
#include <cstddef>
#include <iterator>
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

} // namespace

bool soundsUnlessMuted(const WalkedSource &source) noexcept
{
	return source.input && source.audio && !source.composite && (source.mixers & kTrackBits) != 0 &&
	       !source.monitorOnly;
}

MuteSelection selectMutes(std::span<const WalkedSource> walk)
{
	// MSVC's maps and sets allocate when they are made, and a replay without sound ends
	// with an empty walk each time.
	if (walk.empty()) {
		return {};
	}
	std::vector<WalkedSource> met;
	std::map<std::string_view, size_t> places;
	for (const WalkedSource &source : walk) {
		// It could not be found again to give it back.
		if (source.uuid.empty()) {
			continue;
		}
		const auto [place, first] = places.try_emplace(source.uuid, met.size());
		if (first) {
			met.push_back(source);
		} else if (source.muted) {
			// Its mute can change on another thread between two meetings.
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
		// An airing that starts while the one before is given back goes on with what is
		// held, and so with what the user did to it.
		if (held_.empty()) {
			muted_.clear();
			originals_.clear();
			users_.clear();
			marked_.clear();
			opened_.clear();
		}
		// What the one before left muted is not this one's to hold again.
		for (auto &[uuid, source] : muted_) {
			source.leftMuted = false;
		}
	}
	mute(walk);
}

void ProgramMute::resume(std::span<const WalkedSource> walk)
{
	// Before the walk, which can bring copies of them.
	for (auto &[uuid, source] : muted_) {
		if (std::exchange(source.leftMuted, false)) {
			held_.insert(users_.extract(uuid));
		}
	}
	airing_ = true;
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
	const MuteSelection selection = selectMutes(walk);
	adoptCopies(selection.alreadyMuted);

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
			handToUser(source.uuid, state->muted);
		} else if (!state->muted) {
			hold(source, state->name);
			sources_.setMuted(source.uuid, true);
		}
	}
}

// OBS copies the mute with the source, and studio mode puts private copies on the program.
// Left to the user, a copy of a source muted here would stay silent. One that can be of a
// source that the user muted is left to them all the same.
void ProgramMute::adoptCopies(std::span<const WalkedSource> alreadyMuted)
{
	if (alreadyMuted.empty() && muted_.empty()) {
		return;
	}
	for (const WalkedSource &source : alreadyMuted) {
		if (!source.isPrivate && !held_.contains(source.uuid)) {
			users_.insert(source.uuid);
		}
	}
	// By type and name. A source that the user muted can have taken the name that one muted
	// here had, and the copies of both look the same.
	std::set<std::pair<std::string, std::string>> theirs;
	for (const std::string &uuid : users_) {
		std::optional<SourceState> state = sources_.state(uuid);
		if (state && state->muted && !state->isPrivate) {
			theirs.emplace(std::move(state->kind), std::move(state->name));
		}
	}

	// Any other was muted by the user, and a copy of it has their mute. What was left muted is
	// held again if the replay is heard again.
	const auto heldOrOpen = [&](const std::string &uuid, const std::optional<SourceState> &state) {
		const auto known = muted_.find(uuid);
		return held_.contains(uuid) || (known != muted_.end() && known->second.leftMuted) ||
		       (state && !state->muted);
	};
	std::set<std::pair<std::string_view, std::string_view>> names;
	for (auto &[uuid, source] : muted_) {
		if (source.isPrivate) {
			continue;
		}
		const std::optional<SourceState> state = sources_.state(uuid);
		// Without a name there is nothing to tell a copy by.
		if (state && !state->name.empty()) {
			source.names.insert(state->name);
			originals_[{source.kind, state->name}].insert(source.original);
		}
		if (heldOrOpen(uuid, state)) {
			for (const std::string &name : source.names) {
				names.emplace(source.kind, name);
			}
			if (state) {
				theirs.erase({source.kind, state->name});
			}
		}
	}

	for (const WalkedSource &source : alreadyMuted) {
		if (held_.contains(source.uuid) || users_.contains(source.uuid)) {
			continue;
		}
		const bool canBeTheirs = source.copyOf.empty()
						 ? theirs.contains({source.kind, source.name})
						 : !heldOrOpen(source.copyOf, sources_.state(source.copyOf));
		if (names.contains({source.kind, source.name}) && !canBeTheirs) {
			hold(source, source.name);
		} else {
			users_.insert(source.uuid);
		}
	}
}

std::string ProgramMute::findOriginal(const WalkedSource &source) const
{
	if (!source.isPrivate) {
		return source.uuid;
	}
	const auto named = originals_.find({source.kind, source.name});
	if (named != originals_.end()) {
		// Several can have had the name. Taken for a copy of another one, a copy of the
		// marked one would be opened.
		for (const std::string &original : named->second) {
			if (marked_.contains(original)) {
				return original;
			}
		}
	}
	if (!source.copyOf.empty()) {
		return source.copyOf;
	}
	if (named != originals_.end() && !named->second.empty()) {
		return *named->second.begin();
	}
	return source.uuid;
}

void ProgramMute::hold(const WalkedSource &source, const std::string &name)
{
	std::string original = findOriginal(source);
	if (!name.empty()) {
		originals_[{source.kind, name}].insert(original);
	}
	// Moving strings and merging nodes takes no memory, so it all happens or none of it does.
	std::string kind = source.kind;
	std::set<std::string> held{source.uuid};
	std::set<std::string> names;
	if (!name.empty()) {
		names.insert(name);
	}
	MutedSource &muted = muted_[source.uuid];
	muted.isPrivate = source.isPrivate;
	muted.kind = std::move(kind);
	muted.original = std::move(original);
	muted.setSince.reset();
	muted.names.merge(names);
	held_.merge(held);
}

void ProgramMute::handToUser(const std::string &uuid, bool muted)
{
	const auto known = muted_.find(uuid);
	const bool isCopy = known != muted_.end() && known->second.isPrivate;
	const std::string &original = originalOf(uuid);
	const auto othersStayMuted = [&] {
		return std::any_of(muted_.begin(), muted_.end(), [&](const auto &other) {
			return other.first != uuid && other.second.original == original &&
			       (other.second.leftMuted || held_.contains(other.first));
		});
	};
	// Opening the source takes the mark away from its copies too. Opening one of them does
	// not while another is held: someone who opens one and mutes it again would otherwise
	// find the rest open after the airing.
	if (!muted && marked_.contains(original) && (!isCopy || !othersStayMuted())) {
		opened_.insert(marked_.extract(original));
		marksChanged_ = true;
	} else if (muted && !isCopy) {
		// Of two changes that come close together only this one is told, and the mark was
		// never gone.
		const bool returned = marked_.insert(opened_.extract(original)).inserted;
		marksChanged_ = marksChanged_ || returned;
	}

	if (known != muted_.end()) {
		known->second.leftMuted = false;
	}
	// Moving the node takes no memory, so a source the user has just muted cannot stay held.
	if (auto held = held_.extract(uuid)) {
		users_.insert(std::move(held));
	} else if (!muted && !airing_ && !marked_.contains(original)) {
		// Open like the rest of the program, it is muted with it by a resume().
		users_.erase(uuid);
	} else {
		users_.insert(uuid);
	}
}

bool ProgramMute::leavesMuted(const std::string &uuid) const noexcept
{
	return held_.contains(uuid) && marked_.contains(originalOf(uuid));
}

const std::string &ProgramMute::originalOf(const std::string &uuid) const noexcept
{
	const auto found = muted_.find(uuid);
	return found == muted_.end() ? uuid : found->second.original;
}

bool ProgramMute::leaveMuted(const std::string &original, bool leave)
{
	if (!airing_) {
		return false;
	}
	if (!leave) {
		opened_.erase(original);
		return marked_.erase(original) > 0;
	}
	const auto held = std::find_if(held_.begin(), held_.end(),
				       [&](const std::string &uuid) { return originalOf(uuid) == original; });
	if (held == held_.end() || marked_.contains(original)) {
		return false;
	}

	std::set<std::string> marked{original};
	const auto known = muted_.find(original);
	const bool isPrivate = known != muted_.end() && known->second.isPrivate;
	bool open = false;
	// With only copies of it on the program it is muted as well, since the next copy OBS makes
	// of it has its mute, and also when the user had opened it: this came later.
	if (!isPrivate && !held_.contains(original)) {
		const std::optional<SourceState> state = sources_.state(original);
		open = state && !state->muted;
		if (open) {
			hold({.uuid = original, .name = state->name, .kind = muted_.at(*held).kind, .copyOf = {}},
			     state->name);
		}
		// One that is gone can come back open.
		if (open || !state) {
			users_.erase(original);
		}
	}
	marked_.merge(marked);
	if (open) {
		sources_.setMuted(original, true);
	}
	return true;
}

void ProgramMute::changedOutside(const std::string &uuid, bool muted)
{
	const auto found = muted_.find(uuid);
	if (found == muted_.end()) {
		handToUser(uuid, muted);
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
			handToUser(uuid, muted);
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
	handToUser(uuid, muted);
}

bool ProgramMute::restore(std::span<const WalkedSource> walk)
{
	airing_ = false;
	try {
		adoptCopies(selectMutes(walk).alreadyMuted);
	} catch (const std::bad_alloc &) {
		// Without memory to look for copies, the rest is given back all the same.
		giveBack();
		return mutesInFile_;
	}
	giveBack();
	return mutesInFile_;
}

void ProgramMute::handOverMarked() noexcept
{
	for (auto uuid = held_.begin(); uuid != held_.end();) {
		const auto next = std::next(uuid);
		if (leavesMuted(*uuid)) {
			leaveToUser(held_.extract(uuid));
		}
		uuid = next;
	}
}

void ProgramMute::leaveToUser(std::set<std::string>::node_type uuid) noexcept
{
	muted_.find(uuid.value())->second.leftMuted = true;
	users_.insert(std::move(uuid));
}

void ProgramMute::giveBack()
{
	// Before the first one is given back, which can start the next airing.
	handOverMarked();
	// Giving a source back can also call back in: hand back another, restore the rest, or
	// start the next airing, which keeps what is still held.
	while (!airing_ && !held_.empty()) {
		auto uuid = held_.extract(held_.begin());
		// The user can have muted its source again since the others were handed over.
		if (marked_.contains(originalOf(uuid.value()))) {
			leaveToUser(std::move(uuid));
			continue;
		}
		const std::optional<SourceState> state = sources_.state(uuid.value());
		if (state && state->muted) {
			muted_.at(uuid.value()).setSince = false;
			sources_.setMuted(uuid.value(), false);
		}
	}
}

bool ProgramMute::load(std::span<const MuteJournalEntry> saved, std::span<const WalkedSource> sources)
{
	// What follows can run out of memory, and until it is done nothing else changes.
	mutesInFile_ = mutesInFile_ || !saved.empty();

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

	std::map<std::string, MutedSource> muted;
	std::set<std::string> held;
	const std::vector<MuteJournalEntry> journal = decodeMuteJournal(saved);
	for (const MuteJournalEntry &entry : journal) {
		const WalkedSource *source = nullptr;
		if (const auto found = byUuid.find(entry.uuid); found != byUuid.end()) {
			source = found->second;
		} else if (const auto named = byName.find(entry.name); !entry.name.empty() && named != byName.end()) {
			source = named->second;
		}
		if (source && isPublicInput(*source) && source->muted) {
			MutedSource &found = muted[source->uuid];
			found.kind = source->kind;
			found.original = source->uuid;
			if (!source->name.empty()) {
				found.names.insert(source->name);
			}
			held.insert(source->uuid);
		}
	}

	// Held as if this run had muted them, they are given back with the same care.
	airing_ = false;
	muted_.swap(muted);
	held_.swap(held);
	originals_.clear();
	users_.clear();
	marked_.clear();
	opened_.clear();
	marksChanged_ = false;
	mutesInFile_ = !journal.empty();
	giveBack();
	return mutesInFile_;
}

void ProgramMute::forget() noexcept
{
	airing_ = false;
	muted_.clear();
	originals_.clear();
	held_.clear();
	users_.clear();
	marked_.clear();
	opened_.clear();
	marksChanged_ = false;
	mutesInFile_ = false;
}

std::vector<MuteJournalEntry> ProgramMute::journal() const
{
	std::vector<MuteJournalEntry> entries;
	for (const std::string &uuid : held_) {
		if (!muted_.at(uuid).isPrivate && !leavesMuted(uuid)) {
			std::optional<SourceState> state = sources_.state(uuid);
			// Another source can have taken the name of one that is gone, and undoing
			// its removal brings it back with its UUID.
			entries.push_back({.uuid = uuid, .name = state ? std::move(state->name) : std::string()});
		}
	}
	return entries;
}

void ProgramMute::saved()
{
	mutesInFile_ = std::any_of(held_.begin(), held_.end(), [&](const std::string &uuid) {
		return !muted_.at(uuid).isPrivate && !leavesMuted(uuid);
	});
	marksChanged_ = false;
}

} // namespace tapeloop
