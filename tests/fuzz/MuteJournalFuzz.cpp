// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "core/MutePolicy.hpp"

#include "FuzzInput.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <utility>
#include <vector>

using tapeloop::decodeMuteJournal;
using tapeloop::KeptSource;
using tapeloop::MuteJournalEntry;
using tapeloop::ProgramMute;
using tapeloop::ProgramSources;
using tapeloop::SourceState;
using tapeloop::WalkedSource;
using tapeloop::fuzz::FuzzInput;
using tapeloop::fuzz::require;

namespace {

using Journal = std::vector<MuteJournalEntry>;

// These bound the work of one input.
constexpr int kMaxEvents = 200;
constexpr size_t kMaxSources = 16;
constexpr size_t kMaxMeetings = 16;
constexpr size_t kMaxEntries = 12;
constexpr size_t kMaxDepth = 3;

// Few enough for sources to share them often.
const std::array<std::string, 4> kNames{"", "Camera", "Game", "Mic"};

// Maybe where the policy has nothing to tell the two apart by, and either will do.
enum class Answer { No, Maybe, Yes };

// Who set the mute a source has.
struct MuteOrigin {
	// Of the airing that did it, or zero for the user.
	uint64_t airing = 0;
	// The source it was set on, which a copy takes along.
	std::string uuid;
};

// A source of the collection, with what Tapeloop owes it.
struct Source {
	WalkedSource facts;
	MuteOrigin origin;
	bool there = true;
	// When it was made or last came back.
	uint64_t since = 0;
	// Its mute is Tapeloop's, to give back.
	Answer held = Answer::No;
	// It was held at some moment of this airing.
	Answer everHeld = Answer::No;
	// The user changed its mute during this airing, or had muted it.
	Answer theirs = Answer::No;
	// The names it had when the policy could look at them, since it is held.
	std::set<std::string> names;
	// What the user last set its mute to, if they ever did.
	std::optional<bool> wanted;
	// Whether they were the last to set it.
	bool setByUser = false;
	// What a private copy was made from, back to the first when that was a copy too.
	std::vector<std::string> copyOf;
	// The names that this airing, which keeps it, has for it: those a walk saw it with, and the
	// ones in the list that no other source had.
	std::set<std::string> knownAs;
	// Whether this airing knows of it: it was there when it began, or a walk met it.
	bool known = false;
	// Its name when a walk of this airing last looked.
	std::string seenAs;
	// Whether a walk of this airing took it for a copy of one to keep, which it then stays.
	Answer keptBefore = Answer::No;
};

// A change by the user whose notice is still on its way.
struct Notice {
	std::string uuid;
	bool muted;
};

// What the policy was last told of a source.
struct Reading {
	std::string uuid;
	bool muted = false;
	bool setByUser = false;
};

// What all the meetings of one source in a walk say of it.
struct Meeting {
	WalkedSource first;
	bool everMuted = false;
	// Of the mute it was met with.
	MuteOrigin origin;
	// Whether the airing kept it by then.
	Answer kept = Answer::No;
};

// A call into the policy that has not returned.
struct Call {
	uint64_t begun;
	bool airing;
	// How many times the program had been given back.
	uint64_t endings;
	std::vector<Meeting> met;
	// The sources whose mute was judged by this call.
	std::vector<std::string> judged;
};

struct SavedCollection {
	std::vector<Source> sources;
	Journal journal;
};

bool sounds(const WalkedSource &source)
{
	bool onTrack = false;
	for (uint32_t track = 0; track < 6; ++track) {
		onTrack = onTrack || ((source.mixers >> track) & 1) != 0;
	}
	return onTrack && source.input && source.audio && !source.composite && !source.monitorOnly;
}

// The entry at a place, with the first name that any with its UUID has.
MuteJournalEntry merged(const Journal &journal, size_t place)
{
	MuteJournalEntry entry = journal[place];
	if (!entry.uuid.empty()) {
		entry.name.clear();
		for (const MuteJournalEntry &other : journal) {
			if (other.uuid == entry.uuid && entry.name.empty()) {
				entry.name = other.name;
			}
		}
	}
	return entry;
}

Journal expectedDecode(const Journal &journal)
{
	Journal expected;
	for (size_t i = 0; i < journal.size(); ++i) {
		const MuteJournalEntry entry = merged(journal, i);
		const bool saysNothing = entry.uuid.empty() && entry.name.empty();
		if (!saysNothing && std::find(expected.begin(), expected.end(), entry) == expected.end()) {
			expected.push_back(entry);
		}
	}
	return expected;
}

// OBS with one scene collection, its user and the policy over it. Every source carries what
// the policy must do with it, so each call the policy makes is checked as it comes.
class Collection final : public ProgramSources {
public:
	explicit Collection(FuzzInput &input) : input_(input) { mute_.emplace(*this); }

	void run()
	{
		while (!input_.empty() && events_ > 0) {
			event();
		}
		listening_ = false;
		racing_ = false;
		restore();
		// A save after the replay takes the last of the mutes out of the file.
		save();
		restore();
		require(!mutesInFile_);
		for (const Source &source : sources_) {
			require(!source.there || source.facts.isPrivate || source.facts.uuid.empty() ||
				source.facts.muted == source.wanted.value_or(source.facts.muted));
		}
	}

	std::optional<SourceState> state(const std::string &uuid) noexcept override
	{
		std::optional<SourceState> state;
		if (const Source *source = find(uuid); source && source->there) {
			state = {.name = source->facts.name, .muted = source->facts.muted};
		}
		if (!checking_) {
			const bool setByUser = state && find(uuid)->setByUser;
			lastRead_ = {.uuid = uuid, .muted = state && state->muted, .setByUser = setByUser};
			changeMeanwhile();
		}
		return state;
	}

	void setMuted(const std::string &uuid, bool muted) noexcept override
	{
		require(!uuid.empty());
		Source *source = find(uuid);
		// What it was just found to be, although it can have changed since.
		require(source && source->there && lastRead_.uuid == uuid && lastRead_.muted != muted);
		// Told of a change that it had overwritten, the policy makes it again.
		const bool again = telling_ && calls_.size() == callsBeforeTelling_;
		if (again) {
			require(telling_->uuid == uuid && telling_->muted == muted);
			// Over another change of theirs only when that one is still to be told.
			require(!lastRead_.setByUser || untold(*source));
			source->origin = {.airing = 0, .uuid = uuid};
		} else if (muted) {
			require(!calls_.empty());
			const Meeting *met = metAs(uuid, false);
			require(airing_ && source->held != Answer::Yes && source->theirs != Answer::Yes);
			require(met && sounds(met->first) && keeps(met->first) != Answer::Yes);
			source->origin = {.airing = airings_, .uuid = uuid};
			source->everHeld = Answer::Yes;
			source->names.insert(source->facts.name);
		} else {
			require(!calls_.empty() && source->held != Answer::No);
			// During an airing only what it keeps, held since the one before.
			const Meeting *met = metAs(uuid, true);
			require(!airing_ || (met && keeps(met->first) != Answer::No));
			// The user's own only if they set it too late for the policy to know.
			require(source->origin.airing != 0 || source->held == Answer::Maybe || untold(*source));
		}
		source->held = muted && !again ? Answer::Yes : Answer::No;
		source->theirs = again ? Answer::Yes : Answer::No;
		source->setByUser = false;
		// Before the mute is in place, as a save could come at any moment after it.
		checkJournal();
		source->facts.muted = muted;

		// OBS signals the change now, and whoever listens can do anything.
		if (listening_ && calls_.size() <= kMaxDepth) {
			event();
		}
	}

private:
	void event()
	{
		if (events_ == 0) {
			return;
		}
		--events_;
		switch (input_.byte() % 18) {
		case 1:
			walk(true);
			break;
		case 2:
			walk(false);
			break;
		case 3:
			restore();
			break;
		case 4:
			save();
			break;
		case 5:
			load();
			break;
		case 6:
			if (Source *source = pick()) {
				const uint8_t how = input_.byte();
				changeByUser(*source, (how & 1) != 0);
				if ((how & 2) == 0) {
					tellAll();
				}
			}
			break;
		case 7:
			tellAll();
			break;
		case 8:
			addSource();
			break;
		case 9:
			copyPrivately();
			break;
		case 10:
			if (Source *source = pick()) {
				source->there = false;
				if (source->facts.isPrivate) {
					// Gone for good, and nothing shows when the policy lets go of it.
					source->held = std::min(source->held, Answer::Maybe);
				}
			}
			break;
		case 11:
			bringBack();
			break;
		case 12:
			if (Source *source = pick()) {
				source->facts.name = readName();
			}
			break;
		case 13:
			if (Source *source = pick()) {
				source->facts.mixers = input_.byte();
				source->facts.monitorOnly = input_.flag();
			}
			break;
		case 14:
			mute_->changedOutside("a source of nobody's", input_.flag());
			break;
		case 15:
			listening_ = !listening_;
			break;
		case 16:
			racing_ = !racing_;
			break;
		case 17:
			list_.clear();
			for (const MuteJournalEntry &entry : readJournal()) {
				const auto listed =
					std::find_if(list_.begin(), list_.end(),
						     [&](const KeptSource &other) { return other.uuid == entry.uuid; });
				if (listed != list_.end()) {
					listed->formerNames.push_back(entry.name);
				} else {
					list_.push_back({.uuid = entry.uuid, .name = entry.name});
				}
			}
			break;
		default:
			break;
		}
		checkJournal();
	}

	Source *find(const std::string &uuid)
	{
		const auto found = std::find_if(sources_.begin(), sources_.end(),
						[&](const Source &source) { return source.facts.uuid == uuid; });
		return found == sources_.end() ? nullptr : &*found;
	}

	// How the walk that is muting now met a source it found muted, or unmuted; null when it
	// did not.
	const Meeting *metAs(const std::string &uuid, bool muted) const
	{
		if (calls_.empty()) {
			return nullptr;
		}
		const std::vector<Meeting> &met = calls_.back().met;
		const auto found = std::find_if(met.begin(), met.end(), [&](const Meeting &meeting) {
			return meeting.first.uuid == uuid && meeting.everMuted == muted;
		});
		return found == met.end() ? nullptr : &*found;
	}

	// One of the sources there are, or null.
	Source *pick()
	{
		const uint8_t place = input_.byte();
		if (sources_.empty()) {
			return nullptr;
		}
		Source &source = sources_[place % sources_.size()];
		return source.there ? &source : nullptr;
	}

	std::string readName() { return kNames[input_.byte() % kNames.size()]; }

	// Never one used before, and before or after the others in order.
	std::string newUuid(uint8_t order)
	{
		return static_cast<char>('a' + order % 26) + std::to_string(++uuidsMade_);
	}

	void addSource()
	{
		const uint8_t order = input_.byte();
		const std::string name = readName();
		const bool isPrivate = input_.flag();
		// An input that sounds, but for the bits set.
		const uint8_t odd = input_.byte();
		if (sources_.size() == kMaxSources) {
			return;
		}
		Source source;
		source.facts.uuid = (odd & 0x01) != 0 ? "" : newUuid(order);
		source.facts.name = name;
		source.facts.isPrivate = isPrivate;
		source.facts.input = (odd & 0x02) == 0;
		source.facts.audio = (odd & 0x04) == 0;
		source.facts.composite = (odd & 0x08) != 0;
		source.facts.mixers = (odd & 0x10) != 0 ? 0xC0 : (odd & 0x20) != 0 ? 0x20 : 0xFF;
		source.facts.monitorOnly = (odd & 0x40) != 0;
		source.facts.muted = (odd & 0x80) != 0;
		source.origin.uuid = source.facts.uuid;
		source.since = ++clock_;
		sources_.push_back(source);
	}

	// As studio mode does for its program: the copy has the name and the mute.
	void copyPrivately()
	{
		const Source *original = pick();
		const uint8_t order = input_.byte();
		if (!original || sources_.size() == kMaxSources) {
			return;
		}
		Source copy;
		copy.facts = original->facts;
		copy.facts.uuid = newUuid(order);
		copy.facts.isPrivate = true;
		copy.origin = original->origin;
		copy.copyOf = original->copyOf;
		copy.copyOf.push_back(original->facts.uuid);
		copy.since = ++clock_;
		sources_.push_back(copy);
	}

	// Undoing its removal makes a source again as it was, UUID and mute included.
	void bringBack()
	{
		const uint8_t place = input_.byte();
		if (sources_.empty()) {
			return;
		}
		Source &source = sources_[place % sources_.size()];
		if (!source.there && !source.facts.isPrivate) {
			source.there = true;
			source.since = ++clock_;
			if (source.facts.muted && source.origin.airing != 0) {
				// It can come back too late to be given back.
				source.wanted.reset();
			}
		}
	}

	void changeByUser(Source &source, bool muted)
	{
		source.facts.muted = muted;
		source.origin = {.airing = 0, .uuid = source.facts.uuid};
		source.wanted = muted;
		source.setByUser = true;
		notices_.push_back({source.facts.uuid, muted});
	}

	// What the user does on another thread while Tapeloop or OBS is at work.
	void changeMeanwhile()
	{
		if (!racing_) {
			return;
		}
		const uint8_t change = input_.byte();
		Source *source = (change & 1) != 0 ? pick() : nullptr;
		if (!source) {
			return;
		}
		changeByUser(*source, (change & 2) != 0);
		// The policy can have looked at it before or after, to judge its copies.
		if (!calls_.empty() && source->everHeld != Answer::No) {
			for (const std::string &uuid : calls_.back().judged) {
				Source *copy = find(uuid);
				if (copy && copy->facts.isPrivate &&
				    (copy->held == Answer::Yes || copy->theirs == Answer::Yes)) {
					copy->held = copy->everHeld = copy->theirs = Answer::Maybe;
				}
			}
		}
	}

	bool untold(const Source &source) const
	{
		return std::any_of(notices_.begin(), notices_.end(),
				   [&](const Notice &notice) { return notice.uuid == source.facts.uuid; });
	}

	// Of the changes of each source only the last, in the order they came, as whoever uses the
	// policy has to tell them.
	void tellAll()
	{
		while (!notices_.empty()) {
			const Notice notice = notices_.front();
			notices_.pop_front();
			if (std::any_of(notices_.begin(), notices_.end(),
					[&](const Notice &later) { return later.uuid == notice.uuid; })) {
				continue;
			}
			if (Source *source = find(notice.uuid)) {
				hear(*source, notice.muted);
			}
			const Notice *before = std::exchange(telling_, &notice);
			const size_t callsBefore = std::exchange(callsBeforeTelling_, calls_.size());
			mute_->changedOutside(notice.uuid, notice.muted);
			telling_ = before;
			callsBeforeTelling_ = callsBefore;
		}
	}

	void hear(Source &source, bool muted)
	{
		// The user unmuted it, and it is muted: Tapeloop came later, or the user again,
		// whose notice comes next.
		const bool overwritten = !muted && (!source.there || source.facts.muted);
		// One already given back is only held again if another notice had taken it.
		Answer canBeHeld = source.held;
		if (airing_ && source.held != Answer::Yes) {
			canBeHeld = std::max(source.held, std::min(source.everHeld, source.theirs));
		}
		if (!overwritten || canBeHeld == Answer::No) {
			source.held = Answer::No;
			source.theirs = Answer::Yes;
		} else if (!source.facts.muted) {
			// It went as the user left it, which only shows when it comes back.
			source.held = Answer::Maybe;
			source.theirs = Answer::Yes;
		} else if (canBeHeld == Answer::Yes) {
			source.held = Answer::Yes;
			source.theirs = Answer::No;
			source.origin = {.airing = airings_, .uuid = source.facts.uuid};
		} else {
			source.held = source.theirs = Answer::Maybe;
		}
		if (!source.there) {
			// Nothing can be set on it now, and it comes back as it went.
			source.wanted.reset();
		}
		if (muted && source.facts.muted) {
			source.origin = {.airing = 0, .uuid = source.facts.uuid};
		}
	}

	struct Met {
		WalkedSource facts;
		MuteOrigin origin;
	};

	// The sources met, some more than once, while the user goes on changing mutes.
	std::vector<Met> readWalk()
	{
		std::vector<Met> met;
		const uint8_t shape = input_.byte();
		const size_t count = shape % (kMaxMeetings + 1);
		for (size_t i = 0; i < count; ++i) {
			Source *source = pick();
			const uint8_t change = input_.byte();
			if (!source) {
				continue;
			}
			met.push_back({source->facts, source->origin});
			if ((change & 1) != 0) {
				changeByUser(*source, (change & 2) != 0);
			}
		}
		// What changed during the walk is told before it is passed on, or later.
		if ((shape & 0x80) != 0) {
			const uint64_t loadsBefore = loads_;
			tellAll();
			if (loads_ != loadsBefore) {
				// Of a collection that is no longer there.
				met.clear();
			}
		}
		return met;
	}

	static std::vector<Meeting> summarize(const std::vector<Met> &walk)
	{
		std::vector<Meeting> met;
		for (const Met &source : walk) {
			const auto before = std::find_if(met.begin(), met.end(), [&](const Meeting &meeting) {
				return meeting.first.uuid == source.facts.uuid;
			});
			if (before != met.end()) {
				if (source.facts.muted) {
					before->everMuted = true;
					before->origin = source.origin;
				}
			} else if (!source.facts.uuid.empty()) {
				met.push_back({.first = source.facts,
					       .everMuted = source.facts.muted,
					       .origin = source.origin});
			}
		}
		return met;
	}

	// Whether the policy can take a muted source with this name for a copy of this one.
	static bool passesFor(const Source &original, const std::string &name)
	{
		return original.everHeld != Answer::No && !original.facts.isPrivate && !name.empty() &&
		       original.names.contains(name) &&
		       (original.held != Answer::No || (original.there && !original.facts.muted));
	}

	// Whether a source found muted has a mute of Tapeloop's: by who set it, on the source or
	// on the one it was copied from.
	Answer mutedByTapeloop(const Meeting &meeting)
	{
		if (!meeting.first.isPrivate) {
			return Answer::No;
		}
		const std::string &name = meeting.first.name;
		if (meeting.origin.airing != 0) {
			// Nothing tells it from the user's once its original is the user's, has a
			// name the policy never saw, or was muted by an airing before this one.
			const Source *original = find(meeting.origin.uuid);
			const bool known = meeting.origin.airing == airings_ && original &&
					   original->everHeld == Answer::Yes && passesFor(*original, name);
			return known ? Answer::Yes : Answer::Maybe;
		}
		// Nor from Tapeloop's when it has any name that a source held in this airing has had
		// in it, even if that name is the user's source's by now.
		const bool looksHeld = std::any_of(sources_.begin(), sources_.end(),
						   [&](const Source &source) { return passesFor(source, name); });
		return looksHeld ? Answer::Maybe : Answer::No;
	}

	void judgeMuted(Call &call)
	{
		for (Source &source : sources_) {
			if (source.there && source.everHeld != Answer::No) {
				source.names.insert(source.facts.name);
			}
		}
		for (const Meeting &meeting : call.met) {
			Source *source = find(meeting.first.uuid);
			if (!meeting.everMuted || source->held != Answer::No || source->theirs == Answer::Yes) {
				continue;
			}
			Answer answer = mutedByTapeloop(meeting);
			if (source->theirs == Answer::Maybe) {
				// Still the user's from the airing before, or forgotten and judged now.
				answer = std::min(answer, Answer::Maybe);
			}
			source->held = answer;
			source->everHeld = std::max(source->everHeld, answer);
			source->theirs = answer == Answer::Yes  ? Answer::No
					 : answer == Answer::No ? Answer::Yes
								: Answer::Maybe;
			call.judged.push_back(source->facts.uuid);
		}
	}

	// Whether a source of those that the airing keeps, or of the others it knows, had the name
	// when a walk last looked.
	bool hadName(const std::string &name, bool kept) const
	{
		return !name.empty() && std::any_of(sources_.begin(), sources_.end(), [&](const Source &source) {
			return source.seenAs == name && keptUuids_.contains(source.facts.uuid) == kept;
		});
	}

	// Whether the airing keeps a source met like this: one it was told to keep, or a copy of
	// one of those. Only its name tells a copy, so either will do where that cannot: a copy
	// without a name, one whose source was renamed or removed after it was made and before a
	// walk of this airing looked, unless the list still has that name for it, one whose name
	// another source had by the time a walk met it, and a private source that is no copy of
	// those but has a name of theirs or of the list that no other source has.
	Answer keeps(const WalkedSource &met)
	{
		if (keptUuids_.contains(met.uuid)) {
			return Answer::Yes;
		}
		const Source *source = find(met.uuid);
		if (!source || !met.isPrivate) {
			return Answer::No;
		}
		const bool taken = takenNames_.contains(met.name) && !hadName(met.name, true);
		Answer answer = source->keptBefore;
		for (const std::string &uuid : source->copyOf) {
			const Source *original = keptUuids_.contains(uuid) ? find(uuid) : nullptr;
			if (original) {
				const bool known = original->knownAs.contains(met.name) && !taken;
				answer = std::max(answer, known ? Answer::Yes : Answer::Maybe);
			}
		}
		const bool looksKept = namesOfGone_.contains(met.name) ||
				       std::any_of(sources_.begin(), sources_.end(), [&](const Source &other) {
					       return other.knownAs.contains(met.name);
				       });
		if (looksKept && (!hadName(met.name, false) || hadName(met.name, true))) {
			answer = std::max(answer, Answer::Maybe);
		}
		return answer;
	}

	// The list as it is now, which the airing goes on with whatever becomes of it.
	void beginKeeping()
	{
		keptUuids_.clear();
		for (Source &source : sources_) {
			source.knownAs.clear();
			source.known = source.there;
			source.seenAs.clear();
			source.keptBefore = Answer::No;
		}
		namesOfGone_.clear();
		takenNames_.clear();
		for (const KeptSource &entry : list_) {
			if (!entry.uuid.empty()) {
				keptUuids_.insert(entry.uuid);
			}
			const Source *same = entry.uuid.empty() ? nullptr : find(entry.uuid);
			if (same && same->there) {
				continue;
			}
			for (const Source &source : sources_) {
				if (source.there && isPublicInput(source.facts) && source.facts.name == entry.name &&
				    hasOwnName(source.facts)) {
					keptUuids_.insert(source.facts.uuid);
				}
			}
		}
		for (const KeptSource &entry : list_) {
			Source *source = entry.uuid.empty() ? nullptr : find(entry.uuid);
			std::vector<std::string> names = entry.formerNames;
			names.push_back(entry.name);
			for (const std::string &name : names) {
				const bool taken =
					std::any_of(sources_.begin(), sources_.end(), [&](const Source &other) {
						return other.there && isPublicInput(other.facts) &&
						       other.facts.name == name &&
						       !keptUuids_.contains(other.facts.uuid);
					});
				if (!name.empty() && !taken) {
					(source ? source->knownAs : namesOfGone_).insert(name);
				}
			}
		}
	}

	void lookAtNames(std::vector<Meeting> &met)
	{
		for (const Meeting &meeting : met) {
			find(meeting.first.uuid)->known = true;
		}
		for (Source &source : sources_) {
			source.seenAs.clear();
			if (!source.there || source.facts.name.empty()) {
				continue;
			}
			if (keptUuids_.contains(source.facts.uuid)) {
				source.seenAs = source.facts.name;
				source.knownAs.insert(source.facts.name);
			} else if (source.known && isPublicInput(source.facts)) {
				source.seenAs = source.facts.name;
				takenNames_.insert(source.facts.name);
			}
		}
		for (Meeting &meeting : met) {
			meeting.kept = keeps(meeting.first);
			if (meeting.first.isPrivate) {
				find(meeting.first.uuid)->keptBefore = meeting.kept;
			}
		}
	}

	void endAiring()
	{
		airing_ = false;
		++endings_;
	}

	void beginAiring()
	{
		airing_ = true;
		beginKeeping();
		const auto isHeld = [](Answer least) {
			return [least](const Source &source) {
				return source.held >= least;
			};
		};
		if (std::any_of(sources_.begin(), sources_.end(), isHeld(Answer::Yes))) {
			return;
		}
		// A private one that may be held may keep what the airing before knew.
		const Answer most = std::any_of(sources_.begin(), sources_.end(), isHeld(Answer::Maybe)) ? Answer::Maybe
													 : Answer::No;
		++airings_;
		for (Source &source : sources_) {
			source.theirs = std::min(source.theirs, most);
			source.everHeld = std::min(source.everHeld, most);
			if (most == Answer::No) {
				source.names.clear();
			}
		}
	}

	std::vector<WalkedSource> beginCall(const std::vector<Met> &walk)
	{
		Call call{.begun = ++clock_,
			  .airing = airing_,
			  .endings = endings_,
			  .met = summarize(walk),
			  .judged = {}};
		judgeMuted(call);
		if (airing_) {
			lookAtNames(call.met);
		}
		calls_.push_back(std::move(call));
		std::vector<WalkedSource> facts;
		for (const Met &source : walk) {
			facts.push_back(source.facts);
		}
		return facts;
	}

	void walk(bool start)
	{
		tellAll();
		const std::vector<Met> met = readWalk();
		if (start && !airing_) {
			beginAiring();
		}
		const std::vector<WalkedSource> walk = beginCall(met);
		if (start) {
			mute_->start(walk, std::vector(list_), present());
		} else {
			mute_->walkAgain(walk);
		}
		checkJournal();
		const Call call = std::move(calls_.back());
		calls_.pop_back();
		if (!airing_) {
			checkGivenBack();
			return;
		}
		if (!call.airing || endings_ != call.endings) {
			return;
		}
		for (const Meeting &meeting : call.met) {
			const Source *source = find(meeting.first.uuid);
			if (!source || !source->there || source->since > call.begun || source->theirs != Answer::No ||
			    untold(*source)) {
				continue;
			}
			if (meeting.kept == Answer::Yes) {
				// Nor is it left as the airing before had it.
				require(source->held != Answer::Yes);
				continue;
			}
			// One can have come to be kept from inside this call, with a name.
			if (meeting.everMuted || !sounds(meeting.first) || meeting.kept != Answer::No ||
			    keeps(meeting.first) != Answer::No) {
				continue;
			}
			if (source->facts.muted && source->origin.airing == 0) {
				// Muted by them since it was met, and told before the airing started.
				continue;
			}
			require(source->held == Answer::Yes && source->facts.muted);
		}
	}

	void restore()
	{
		tellAll();
		const std::vector<Met> met = readWalk();
		endAiring();
		const std::vector<WalkedSource> walk = beginCall(met);
		const bool saveNeeded = mute_->restore(walk);
		calls_.pop_back();
		require(saveNeeded == mutesInFile_);
		checkGivenBack();
	}

	void checkGivenBack()
	{
		// A replay that started meanwhile keeps what was still held.
		if (airing_) {
			return;
		}
		for (Source &source : sources_) {
			require(source.held != Answer::Yes || !source.there || !source.facts.muted || untold(source));
			source.held = Answer::No;
		}
		require(journalNow().empty());
	}

	Journal journalNow()
	{
		checking_ = true;
		Journal journal = mute_->journal();
		checking_ = false;
		return journal;
	}

	void save()
	{
		tellAll();
		checkJournal();
		saved_.sources.clear();
		for (const Source &source : sources_) {
			if (source.there && !source.facts.isPrivate) {
				saved_.sources.push_back(source);
			}
		}
		// OBS has written the sources, and asks for the journal later.
		changeMeanwhile();
		saved_.journal = journalNow();
		require(decodeMuteJournal(saved_.journal) == saved_.journal);
		changeMeanwhile();
		mute_->saved();
		mutesInFile_ = !saved_.journal.empty();
	}

	std::string readText()
	{
		const std::span<const uint8_t> text = input_.bytes(input_.byte() % 8);
		return {text.begin(), text.end()};
	}

	Journal readJournal()
	{
		Journal journal(input_.byte() % (kMaxEntries + 1));
		for (MuteJournalEntry &entry : journal) {
			const uint8_t kind = input_.byte();
			if (const Source *source = (kind & 1) != 0 ? pick() : nullptr) {
				entry.uuid = source->facts.uuid;
			} else if ((kind & 2) != 0) {
				entry.uuid = readText();
			}
			entry.name = (kind & 4) != 0 ? readText() : readName();
		}
		return journal;
	}

	static bool isPublicInput(const WalkedSource &source)
	{
		return !source.uuid.empty() && !source.isPrivate && source.input;
	}

	// The sources there are, as they are now.
	std::vector<WalkedSource> present() const
	{
		std::vector<WalkedSource> facts;
		for (const Source &source : sources_) {
			if (source.there) {
				facts.push_back(source.facts);
			}
		}
		return facts;
	}

	// Whether no other public input has its name.
	bool hasOwnName(const WalkedSource &source) const
	{
		const auto sharesName = [&](const Source &other) {
			return other.there && isPublicInput(other.facts) && other.facts.name == source.name;
		};
		return !source.name.empty() && std::count_if(sources_.begin(), sources_.end(), sharesName) == 1;
	}

	// Whether the journal plainly names a source of the collection: by its UUID or, in an
	// entry whose UUID nothing has, by a name that no other public input has.
	bool named(const WalkedSource &source, const Journal &journal) const
	{
		if (!isPublicInput(source)) {
			return false;
		}
		const bool onlyOne = hasOwnName(source);
		for (size_t i = 0; i < journal.size(); ++i) {
			const MuteJournalEntry entry = merged(journal, i);
			if (entry.uuid == source.uuid) {
				return true;
			}
			const bool uuidIsThere =
				!entry.uuid.empty() &&
				std::any_of(sources_.begin(), sources_.end(),
					    [&](const Source &other) { return other.facts.uuid == entry.uuid; });
			if (!uuidIsThere && onlyOne && entry.name == source.name) {
				return true;
			}
		}
		return false;
	}

	// The file as last saved or what is there now, with the journal of the file or any other.
	void load()
	{
		++loads_;
		const uint8_t how = input_.byte();
		const bool ownJournal = (how & 1) == 0;
		const bool fromFile = (how & 2) == 0;
		const bool duplicated = (how & 4) != 0;
		const bool crashed = (how & 8) != 0;
		const Journal journal = ownJournal ? saved_.journal : readJournal();
		if (fromFile) {
			sources_ = saved_.sources;
		} else {
			std::erase_if(sources_, [](const Source &source) { return !source.there; });
		}
		if (crashed && calls_.empty() && !telling_) {
			mute_.emplace(*this);
		}

		std::vector<WalkedSource> loaded;
		++airings_;
		for (Source &source : sources_) {
			if (duplicated && !source.facts.uuid.empty()) {
				source.facts.uuid = newUuid(input_.byte());
			}
			loaded.push_back(source.facts);
		}
		for (Source &source : sources_) {
			bool owed = named(source.facts, journal);
			if (ownJournal && fromFile) {
				// Nobody edited the file, so it owes what was held when it was saved. A
				// duplicate has only the names to say it, when they can.
				const bool wasHeld = source.held == Answer::Yes;
				require(owed == wasHeld || (duplicated && !owed));
				owed = wasHeld && (!duplicated || hasOwnName(source.facts));
			}
			source.held = owed && source.facts.muted ? Answer::Yes : Answer::No;
			source.everHeld = source.held;
			source.theirs = Answer::No;
			source.names = {source.facts.name};
			if (source.held == Answer::Yes) {
				source.origin = {.airing = airings_, .uuid = source.facts.uuid};
			}
			source.since = ++clock_;
			source.wanted.reset();
			source.setByUser = false;
			// Of a source of the collection before.
			source.copyOf.clear();
		}
		notices_.clear();
		const Journal expected = expectedDecode(journal);
		require(decodeMuteJournal(journal) == expected);
		mutesInFile_ = !expected.empty();
		endAiring();
		beginCall({});
		const bool saveNeeded = mute_->load(journal, loaded);
		calls_.pop_back();
		require(saveNeeded == mutesInFile_);
		checkGivenBack();
	}

	// The journal has every public source held, with its name of now, and no other. It can
	// already lack one that the policy found changed before it was told, or gone while it was
	// giving back.
	void checkJournal()
	{
		const Journal journal = journalNow();
		size_t explained = 0;
		for (Source &source : sources_) {
			const auto entry =
				std::find_if(journal.begin(), journal.end(), [&](const MuteJournalEntry &listed) {
					return listed.uuid == source.facts.uuid;
				});
			if (entry != journal.end()) {
				require(source.held != Answer::No && !source.facts.isPrivate);
				require(entry->name == (source.there ? source.facts.name : ""));
				source.held = Answer::Yes;
				++explained;
			} else if (source.held != Answer::No && !source.facts.isPrivate) {
				require(source.held == Answer::Maybe || source.theirs == Answer::Yes ||
					untold(source) || (!source.there && !airing_));
				source.held = Answer::No;
				source.theirs = std::max(source.theirs, Answer::Maybe);
			}
		}
		require(explained == journal.size());
	}

	FuzzInput &input_;
	int events_ = kMaxEvents;
	std::vector<Source> sources_;
	// What the user chose to keep, for the airings to come.
	std::vector<KeptSource> list_;
	// What the list stands for in this airing.
	std::set<std::string> keptUuids_;
	// The names it has for sources that nothing says any more which they were.
	std::set<std::string> namesOfGone_;
	// Those that others it knows of had when one of its walks looked.
	std::set<std::string> takenNames_;
	SavedCollection saved_;
	std::optional<ProgramMute> mute_;
	std::vector<Call> calls_;
	std::deque<Notice> notices_;
	Reading lastRead_;
	// The notice that the policy is being told, and the calls into it that had not returned
	// by then.
	const Notice *telling_ = nullptr;
	size_t callsBeforeTelling_ = 0;
	uint64_t clock_ = 0;
	uint64_t uuidsMade_ = 0;
	uint64_t airings_ = 0;
	uint64_t loads_ = 0;
	uint64_t endings_ = 0;
	bool airing_ = false;
	bool mutesInFile_ = false;
	// Whether something acts on the signals of the policy's own mutes.
	bool listening_ = false;
	// Whether the user changes mutes while the policy or a save is at work.
	bool racing_ = false;
	// The journal is asked for by a check, which is no moment for anything to happen.
	bool checking_ = false;
};

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
	FuzzInput input(data, size);
	Collection(input).run();
	return 0;
}
