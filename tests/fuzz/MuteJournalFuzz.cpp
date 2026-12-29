// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "core/MutePolicy.hpp"

#include "FuzzInput.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <utility>
#include <vector>

using tapeloop::decodeMuteJournal;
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
const std::array<std::string, 2> kKinds{"capture", "browser"};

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
	// It was left muted when the program was given back, and the user has not touched it since.
	Answer left = Answer::No;
	// The names it had when the policy could look at them, since it is held.
	std::set<std::string> names;
	// What the user last set its mute to, if they ever did.
	std::optional<bool> wanted;
	// Whether they were the last to set it.
	bool setByUser = false;
	// The source that its marks go by, since the policy last came to hold it.
	std::string original;
	bool heldAtLastCheck = false;
	// Undoing its removal brought it back open, and nobody has touched its mute since.
	bool cameBackOpen = false;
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

enum class Walk { Start, Resume, Again };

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
			state = {.name = source->facts.name,
				 .kind = source->facts.kind,
				 .isPrivate = source->facts.isPrivate,
				 .muted = source->facts.muted};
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
		// Told of a change that it had overwritten, the policy makes it again. Its signal can
		// have another source marked, which is no change made again.
		const bool again = telling_ && calls_.size() == callsBeforeTelling_ && uuid != marking_;
		if (again) {
			require(telling_->uuid == uuid && telling_->muted == muted);
			// Over another change of theirs only when that one is still to be told.
			require(!lastRead_.setByUser || untold(*source));
			source->origin = {.airing = 0, .uuid = uuid};
		} else if (muted) {
			require(airing_ && source->held != Answer::Yes);
			if (uuid == marking_) {
				// Once, and only the source whose copies were marked, opened by the user or
				// not.
				marking_.clear();
				require(!source->facts.isPrivate);
			} else {
				require(source->theirs != Answer::Yes && !calls_.empty());
				const Meeting *met = metUnmuted(uuid);
				require(met && sounds(met->first));
			}
			source->origin = {.airing = airings_, .uuid = uuid};
			source->everHeld = Answer::Yes;
			source->names.insert(source->facts.name);
		} else {
			handOverMarked(uuid);
			require(!calls_.empty() && !airing_ && source->held != Answer::No);
			// The user's own only if they set it too late for the policy to know.
			require(source->origin.airing != 0 || source->held == Answer::Maybe || untold(*source));
		}
		source->held = muted && !again ? Answer::Yes : Answer::No;
		if (!again) {
			source->theirs = Answer::No;
		} else if (muted || airing_) {
			source->theirs = Answer::Yes;
		}
		source->setByUser = false;
		source->cameBackOpen = false;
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
		case 0:
			mark();
			break;
		case 1:
			walk(Walk::Start);
			break;
		case 2:
			walk(Walk::Again);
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
					source->left = std::min(source->left, Answer::Maybe);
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
			// Only a replay that has begun can be heard again.
			walk(airings_ == 0 ? Walk::Start : Walk::Resume);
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

	// How the walk that is muting now met a source it found unmuted, or null.
	const Meeting *metUnmuted(const std::string &uuid) const
	{
		if (calls_.empty()) {
			return nullptr;
		}
		const std::vector<Meeting> &met = calls_.back().met;
		const auto found = std::find_if(met.begin(), met.end(), [&](const Meeting &meeting) {
			return meeting.first.uuid == uuid && !meeting.everMuted;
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
		const uint8_t called = input_.byte();
		const bool isPrivate = input_.flag();
		// An input that sounds, but for the bits set.
		const uint8_t odd = input_.byte();
		if (sources_.size() == kMaxSources) {
			return;
		}
		Source source;
		source.facts.uuid = (odd & 0x01) != 0 ? "" : newUuid(order);
		source.facts.name = kNames[called % kNames.size()];
		source.facts.kind = kKinds[called / kNames.size() % kKinds.size()];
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
		if (!original->facts.isPrivate) {
			// Whoever walks cannot always tell.
			copy.facts.copyOf = order < 0x80 ? "" : original->facts.uuid;
		}
		copy.origin = original->origin;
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
			source.cameBackOpen = !source.facts.muted;
			if (!source.facts.muted && mute_->holds(source.facts.uuid)) {
				doubtMark(mute_->originalOf(source.facts.uuid));
			}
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
		source.cameBackOpen = false;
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
		if (!calls_.empty() && !source->facts.isPrivate) {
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
			const std::string original = mute_->originalOf(notice.uuid);
			if (std::any_of(notices_.begin(), notices_.end(),
					[&](const Notice &later) { return later.uuid == notice.uuid; })) {
				if (!notice.muted) {
					// The policy may have found it open all the same.
					doubtMark(original);
				}
				continue;
			}
			Source *source = find(notice.uuid);
			const Answer opensAll = notice.muted ? Answer::No : takesMark(notice.uuid);
			if (source) {
				const Answer stays = opensAll == Answer::No    ? Answer::Yes
						     : opensAll == Answer::Yes ? Answer::No
									       : Answer::Maybe;
				hear(*source, notice.muted, std::min(stays, marked(original)));
			}
			if (const auto asked = asked_.find(original);
			    notice.muted && source && !source->facts.isPrivate && asked != asked_.end()) {
				// An opening may have taken the mark, and muting the source gives it back.
				marks_[original] = std::max(marked(original), asked->second);
			}
			const int eventsBefore = events_;
			const Notice *before = std::exchange(telling_, &notice);
			const size_t callsBefore = std::exchange(callsBeforeTelling_, calls_.size());
			mute_->changedOutside(notice.uuid, notice.muted);
			telling_ = before;
			callsBeforeTelling_ = callsBefore;
			if (opensAll == Answer::No) {
				continue;
			}
			if (mute_->holds(notice.uuid)) {
				if (const Source *held = find(notice.uuid); !held || !held->there) {
					// A walk may have found it open before it went.
					doubtMark(original);
				}
			} else if (opensAll == Answer::Yes && events_ == eventsBefore) {
				marks_.erase(original);
			} else {
				doubtMark(original);
			}
		}
		checkMarks();
	}

	// Whether the policy holds a source that a mark on this one covers.
	bool anyHeld(const std::string &original) const
	{
		return std::any_of(sources_.begin(), sources_.end(), [&](const Source &source) {
			return mute_->holds(source.facts.uuid) && mute_->originalOf(source.facts.uuid) == original;
		});
	}

	// Whether opening it takes the mark that covers it: the source itself does, and of its
	// copies the last that is to stay muted, or was left so.
	Answer takesMark(const std::string &uuid) const
	{
		const std::string original = mute_->originalOf(uuid);
		Answer othersStay = Answer::No;
		for (const Source &source : sources_) {
			if (source.facts.uuid == uuid) {
				if (!source.facts.isPrivate) {
					return Answer::Yes;
				}
			} else if (mute_->originalOf(source.facts.uuid) == original) {
				othersStay = std::max(othersStay,
						      mute_->holds(source.facts.uuid) ? Answer::Yes : source.left);
			}
		}
		return othersStay == Answer::No ? Answer::Yes : othersStay == Answer::Yes ? Answer::No : Answer::Maybe;
	}

	// Whether the user opened one of those, and the policy may know by its state alone.
	bool openedUntold(const std::string &original) const
	{
		const auto opened = [&](const Notice &notice) {
			return !notice.muted && mute_->originalOf(notice.uuid) == original;
		};
		// One that was gone when the policy was told is held until it is seen open.
		const auto cameBackOpen = [&](const Source &source) {
			return source.there && !source.facts.muted && mute_->holds(source.facts.uuid) &&
			       mute_->originalOf(source.facts.uuid) == original;
		};
		return (telling_ && opened(*telling_)) || std::any_of(notices_.begin(), notices_.end(), opened) ||
		       std::any_of(sources_.begin(), sources_.end(), cameBackOpen);
	}

	// Whether the user muted a source again that they had marked and opened, which gives its
	// mark back, and the policy may know by its state alone.
	bool mutedUntold(const std::string &original) const
	{
		const auto muted = [&](const Notice &notice) {
			return notice.muted && notice.uuid == original;
		};
		return asked_.contains(original) &&
		       ((telling_ && muted(*telling_)) || std::any_of(notices_.begin(), notices_.end(), muted));
	}

	Answer marked(const std::string &original) const
	{
		const auto mark = marks_.find(original);
		return mark == marks_.end() ? Answer::No : mark->second;
	}

	void doubtMark(const std::string &original)
	{
		if (const auto mark = marks_.find(original); mark != marks_.end()) {
			mark->second = Answer::Maybe;
		}
	}

	// The user marks one of the sources to be left muted, or takes the mark back, whether or
	// not anything can come of it.
	void mark()
	{
		tellAll();
		const bool leave = !input_.flag();
		const Source *picked = pick();
		if (!picked) {
			return;
		}
		const std::string original = mute_->originalOf(picked->facts.uuid);
		const Answer before = marked(original);
		const bool canChange = airing_ && (!leave || anyHeld(original));
		const bool changes = canChange && before != (leave ? Answer::Yes : Answer::No);
		const bool known = before != Answer::Maybe && !openedUntold(original) && !mutedUntold(original);
		if (changes) {
			if (leave) {
				marks_[original] = openedUntold(original) ? Answer::Maybe : Answer::Yes;
			} else {
				marks_.erase(original);
			}
		}
		if (canChange) {
			// Taken back, it is so for a mark that an opening took as well.
			if (leave) {
				asked_[original] = Answer::Yes;
			} else {
				asked_.erase(original);
			}
		}
		const uint64_t loadsBefore = loads_;
		const uint64_t endingsBefore = endings_;
		const std::string markingBefore = std::exchange(marking_, changes && leave ? original : "");
		const Source *covering = find(original);
		const bool gone = covering && !covering->there;
		const bool changed = mute_->leaveMuted(original, leave);
		marking_ = markingBefore;
		require(changed == changes || !known);
		if (!changed || !leave || loads_ != loadsBefore || endings_ != endingsBefore) {
			return;
		}
		Source *source = find(original);
		if (gone && !mute_->holds(original)) {
			// It can be muted as any other once it is back.
			source->theirs = Answer::No;
		}
		// The next copy of it has its mute, unless someone opened it as it was set.
		require(!source || !source->there || source->facts.isPrivate || source->facts.muted ||
			marked(original) != Answer::Yes || untold(*source));
	}

	// Every source held is to be left muted when the one it goes by is marked, and only then.
	void checkMarks()
	{
		// A walk can meet a copy of a marked source and then find that source open.
		std::set<std::string> unsure;
		for (Source &source : sources_) {
			const std::string &uuid = source.facts.uuid;
			if (!mute_->holds(uuid)) {
				require(!mute_->leavesMuted(uuid));
				source.heldAtLastCheck = false;
				continue;
			}
			const std::string original = mute_->originalOf(uuid);
			const bool opened = openedUntold(original);
			const bool sure = marked(original) != Answer::Maybe && !opened && !mutedUntold(original);
			const bool left = mute_->leavesMuted(uuid);
			require(!sure || left == (marked(original) == Answer::Yes));
			if (!sure) {
				unsure.insert(original);
			}
			if (left) {
				const Source *covering = find(original);
				// Told of a mute that gives the mark back, the policy may still have to
				// set it again.
				const bool toldMuted = telling_ && telling_->uuid == original && telling_->muted;
				require(opened || toldMuted || !covering || !covering->there ||
					covering->facts.isPrivate || covering->facts.muted || covering->cameBackOpen);
				marks_[original] = opened ? Answer::Maybe : Answer::Yes;
				asked_[original] = Answer::Yes;
			} else {
				marks_.erase(original);
			}
			// Held again by a notice that came late, it goes by the same one as before.
			if (source.original != original) {
				require(!source.heldAtLastCheck);
				// Of all those it can be a copy of, a marked one goes first.
				require(source.facts.isPrivate || original == uuid);
				require(source.facts.copyOf.empty() || original == source.facts.copyOf || left ||
					unsure.contains(original));
				source.original = original;
			}
			source.heldAtLastCheck = true;
		}
	}

	// Once the program is given back, what is marked is the user's, muted.
	void handOverMarked(const std::string &beingOpened = {})
	{
		for (Source &source : sources_) {
			const std::string &uuid = source.facts.uuid;
			const std::string original = mute_->originalOf(uuid);
			const Answer mark = marked(original);
			if (source.held == Answer::No || mark == Answer::No || mute_->holds(uuid)) {
				continue;
			}
			// Met as the program was given back, it was held at no check.
			source.original = original;
			const bool sure = mark == Answer::Yes;
			// One that may have been found open and let go is not theirs for that.
			source.theirs = sure ? std::max(source.theirs, source.held) : Answer::Maybe;
			source.left = sure ? source.held : Answer::Maybe;
			source.held = sure ? Answer::No : Answer::Maybe;
			if (uuid != beingOpened && source.facts.muted && source.origin.airing != 0) {
				source.origin = {.airing = 0, .uuid = uuid};
				source.wanted = true;
			}
		}
	}

	// Heard again, the replay holds what it had left muted.
	void holdLeft()
	{
		for (Source &source : sources_) {
			const Answer left = std::exchange(source.left, Answer::No);
			if (left == Answer::No) {
				continue;
			}
			if (!source.facts.muted) {
				// The walk may find it open, and with it take the mark.
				doubtMark(mute_->originalOf(source.facts.uuid));
			}
			source.held = left;
			source.theirs = left == Answer::Yes ? Answer::No : Answer::Maybe;
			if (source.facts.muted && !source.setByUser) {
				source.wanted.reset();
				if (left == Answer::Yes) {
					source.origin = {.airing = airings_, .uuid = source.facts.uuid};
				}
			}
		}
	}

	// The policy is told of a change by the user. The mark that the source goes by may stay, and
	// with it the mute of its copies.
	void hear(Source &source, bool muted, Answer markStays)
	{
		source.left = Answer::No;
		// The user unmuted it, and it is muted: Tapeloop came later, or the user again,
		// whose notice comes next.
		const bool overwritten = !muted && (!source.there || source.facts.muted);
		// One already given back is only held again if another notice had taken it.
		Answer canBeHeld = source.held;
		if (airing_ && source.held != Answer::Yes) {
			canBeHeld = std::max(source.held, std::min(source.everHeld, source.theirs));
		}
		if (!overwritten || canBeHeld == Answer::No) {
			source.theirs = Answer::Yes;
			if (!muted && !airing_) {
				// Open like the rest of the program, unless it is a copy of one that
				// stays muted, or was still to be given back, which one found open may
				// have been without a call.
				source.theirs = source.held == Answer::No ? markStays : Answer::Maybe;
			}
			source.held = Answer::No;
		} else if (!source.facts.muted) {
			// It went as the user left it, which only shows when it comes back.
			source.held = Answer::Maybe;
			source.theirs = airing_ ? Answer::Yes : Answer::Maybe;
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
				met.push_back({source.facts, source.facts.muted, source.origin});
			}
		}
		return met;
	}

	// Whether the policy holds a source, left it muted, or finds it open.
	static Answer heldOrOpen(const Source &source)
	{
		return source.there && !source.facts.muted ? Answer::Yes : std::max(source.held, source.left);
	}

	// Whether the policy can take a muted copy for one of this source.
	static bool passesFor(const Source &original, const WalkedSource &copy)
	{
		return original.everHeld != Answer::No && !original.facts.isPrivate && !copy.name.empty() &&
		       original.names.contains(copy.name) && original.facts.kind == copy.kind &&
		       heldOrOpen(original) != Answer::No;
	}

	// Whether the policy has to leave a muted copy as it is, for one that can be of a source
	// that the user muted.
	Answer canBeTheirs(const WalkedSource &copy)
	{
		if (!copy.copyOf.empty()) {
			const Source *original = find(copy.copyOf);
			const Answer notTheirs = original ? heldOrOpen(*original) : Answer::No;
			return notTheirs == Answer::Yes  ? Answer::No
			       : notTheirs == Answer::No ? Answer::Yes
							 : Answer::Maybe;
		}
		Answer theirs = Answer::No;
		Answer ours = Answer::No;
		for (const Source &source : sources_) {
			if (!source.there || source.facts.isPrivate || source.facts.name != copy.name ||
			    source.facts.kind != copy.kind) {
				continue;
			}
			if (passesFor(source, copy)) {
				ours = std::max(ours, std::min(source.everHeld, heldOrOpen(source)));
			}
			if (heldOrOpen(source) != Answer::Yes) {
				const bool sure = source.theirs == Answer::Yes && heldOrOpen(source) == Answer::No;
				theirs = std::max(theirs, sure ? Answer::Yes : std::min(source.theirs, Answer::Maybe));
			}
		}
		return ours == Answer::Yes ? Answer::No : ours == Answer::No ? theirs : std::min(theirs, Answer::Maybe);
	}

	// Whether a source found muted has a mute of Tapeloop's: by who set it, on the source or
	// on the one it was copied from.
	Answer mutedByTapeloop(const Meeting &meeting)
	{
		const WalkedSource &facts = meeting.first;
		const Answer doubt = facts.isPrivate ? canBeTheirs(facts) : Answer::Yes;
		if (doubt == Answer::Yes) {
			return Answer::No;
		}
		if (meeting.origin.airing != 0) {
			// Nothing tells it from the user's once its original is the user's, has a
			// name the policy never saw, or was muted by an airing before this one.
			const Source *original = find(meeting.origin.uuid);
			const bool known = meeting.origin.airing == airings_ && original &&
					   original->everHeld == Answer::Yes && original->left != Answer::Maybe &&
					   passesFor(*original, facts);
			return known && doubt == Answer::No ? Answer::Yes : Answer::Maybe;
		}
		// Nor from Tapeloop's when it has the name of a source that is.
		const bool looksHeld = std::any_of(sources_.begin(), sources_.end(),
						   [&](const Source &source) { return passesFor(source, facts); });
		return looksHeld ? Answer::Maybe : Answer::No;
	}

	void judgeMuted(Call &call)
	{
		for (Source &source : sources_) {
			if (source.there && source.everHeld != Answer::No) {
				source.names.insert(source.facts.name);
			}
		}
		// The public ones first, since a copy can have the name of any of them.
		std::vector<Meeting> met = call.met;
		std::stable_partition(met.begin(), met.end(),
				      [](const Meeting &meeting) { return !meeting.first.isPrivate; });
		for (const Meeting &meeting : met) {
			Source *source = find(meeting.first.uuid);
			if (!meeting.everMuted || source->held != Answer::No || source->theirs == Answer::Yes) {
				continue;
			}
			Answer answer = mutedByTapeloop(meeting);
			const bool opened = source->there && !source->facts.muted && !untold(*source);
			if (source->theirs == Answer::Maybe || opened) {
				// Still the user's from the airing before, or forgotten and judged now.
				// Or opened since it was met, and told before the walk was passed on.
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

	void endAiring()
	{
		airing_ = false;
		++endings_;
		for (Source &source : sources_) {
			if (source.held != Answer::No && source.theirs == Answer::Yes && !source.facts.muted) {
				// Let go of as it is, for a replay that starts meanwhile to mute.
				source.held = source.theirs = Answer::Maybe;
			}
		}
	}

	void beginAiring()
	{
		airing_ = true;
		for (Source &source : sources_) {
			source.left = Answer::No;
		}
		const auto isHeld = [](Answer least) {
			return [least](const Source &source) {
				return source.held >= least;
			};
		};
		if (std::any_of(sources_.begin(), sources_.end(), isHeld(Answer::Yes))) {
			return;
		}
		if (std::none_of(sources_.begin(), sources_.end(), isHeld(Answer::Maybe))) {
			marks_.clear();
			asked_.clear();
		}
		for (auto *answers : {&marks_, &asked_}) {
			for (auto &[original, answer] : *answers) {
				answer = Answer::Maybe;
			}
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
		calls_.push_back(std::move(call));
		std::vector<WalkedSource> facts;
		for (const Met &source : walk) {
			facts.push_back(source.facts);
		}
		return facts;
	}

	void walk(Walk kind)
	{
		tellAll();
		const std::vector<Met> met = readWalk();
		if (kind == Walk::Resume) {
			airing_ = true;
			holdLeft();
		} else if (kind == Walk::Start && !airing_) {
			beginAiring();
		}
		const std::vector<WalkedSource> walk = beginCall(met);
		switch (kind) {
		case Walk::Start:
			mute_->start(walk);
			break;
		case Walk::Resume:
			mute_->resume(walk);
			break;
		case Walk::Again:
			mute_->walkAgain(walk);
			break;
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
			if (meeting.everMuted || !sounds(meeting.first) || !source || !source->there ||
			    source->since > call.begun || source->theirs != Answer::No || untold(*source)) {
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
		handOverMarked();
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
		for (Source &source : saved_.sources) {
			if (mute_->leavesMuted(source.facts.uuid)) {
				source.held = Answer::No;
			}
		}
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

	// Whether no other public input has its name.
	bool hasOwnName(const WalkedSource &source) const
	{
		const auto sharesName = [&](const Source &other) {
			return !other.facts.uuid.empty() && !other.facts.isPrivate && other.facts.input &&
			       other.facts.name == source.name;
		};
		return !source.name.empty() && std::count_if(sources_.begin(), sources_.end(), sharesName) == 1;
	}

	// Whether the journal plainly names a source of the collection: by its UUID or, in an
	// entry whose UUID nothing has, by a name that no other public input has.
	bool named(const WalkedSource &source, const Journal &journal) const
	{
		if (source.uuid.empty() || source.isPrivate || !source.input) {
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
			source.left = Answer::No;
			source.names = {source.facts.name};
			if (source.held == Answer::Yes) {
				source.origin = {.airing = airings_, .uuid = source.facts.uuid};
			}
			source.since = ++clock_;
			source.wanted.reset();
			source.setByUser = false;
			source.original.clear();
			source.heldAtLastCheck = false;
		}
		notices_.clear();
		marks_.clear();
		asked_.clear();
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

	// The journal has every public source held, with its name of now, and no other, but for
	// the ones to be left muted. It can already lack one that the policy found changed before
	// it was told, or gone while it was giving back.
	void checkJournal()
	{
		checkMarks();
		const Journal journal = journalNow();
		size_t explained = 0;
		for (Source &source : sources_) {
			const auto entry =
				std::find_if(journal.begin(), journal.end(), [&](const MuteJournalEntry &listed) {
					return listed.uuid == source.facts.uuid;
				});
			if (entry != journal.end()) {
				require(source.held != Answer::No && !source.facts.isPrivate);
				require(!mute_->leavesMuted(source.facts.uuid));
				require(entry->name == (source.there ? source.facts.name : ""));
				if (source.held == Answer::Maybe && source.facts.muted && !source.setByUser) {
					// It was left muted, and is held again with the mute it had.
					source.origin = {.airing = airings_, .uuid = source.facts.uuid};
				}
				source.held = Answer::Yes;
				++explained;
			} else if (mute_->leavesMuted(source.facts.uuid)) {
				require(source.held != Answer::No);
			} else if (source.held != Answer::No && !source.facts.isPrivate) {
				require(source.held == Answer::Maybe || source.theirs == Answer::Yes ||
					untold(source) || (!source.there && !airing_) ||
					(!source.facts.muted && source.theirs == Answer::Maybe));
				source.held = Answer::No;
				source.theirs = std::max(source.theirs, Answer::Maybe);
			}
		}
		require(explained == journal.size());
	}

	FuzzInput &input_;
	int events_ = kMaxEvents;
	std::vector<Source> sources_;
	SavedCollection saved_;
	std::optional<ProgramMute> mute_;
	std::vector<Call> calls_;
	std::deque<Notice> notices_;
	Reading lastRead_;
	// What is to be left muted, by the source that the marks go by.
	std::map<std::string, Answer> marks_;
	// What the user asked to have left muted and has not taken back, opened since or not.
	std::map<std::string, Answer> asked_;
	// The source that the mark being made can mute, or none.
	std::string marking_;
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
