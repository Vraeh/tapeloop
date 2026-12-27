// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

#include <chrono>
#include <cstdint>
#include <map>
#include <optional>
#include <set>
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

// A source met in a walk of what the program mixes, or among those of a loaded collection,
// as it was then.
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

// A source that the user wants to go on hearing over a replay with sound, as saved with the
// settings. The name finds it when its UUID is gone.
struct KeptSource {
	std::string uuid;
	std::string name;

	bool operator==(const KeptSource &) const = default;
};

// The sources that go on sounding over a replay with sound.
struct KeptSources {
	std::set<std::string> uuids;
	// Old ones too: a private copy that studio mode or a transition shows has a UUID of its
	// own and the name its source had when it was made.
	std::set<std::string> names;
	// Found by a name that another source can take later.
	std::set<std::string> copies;

	bool has(const WalkedSource &source) const noexcept;
};

// What a saved list stands for among the sources of the collection, each given once: the
// source with the UUID or, when no source has it, the only public input with the name. The
// UUID of a source that is gone stays, since undoing its removal brings it back with it.
KeptSources matchKeptSources(std::span<const KeptSource> list, std::span<const WalkedSource> sources);

// What one walk found, each source once and in the order it was first met.
struct MuteSelection {
	// Private ones are among them: they are muted and given back like the rest, but have
	// no place in a journal that is saved. The kept ones are not.
	std::vector<WalkedSource> toMute;
	// Every source found muted, whether or not it would sound or is kept.
	std::vector<WalkedSource> alreadyMuted;
};

// A source can be met more than once, and its mute can change on another thread between
// two meetings: found muted in any of them, it counts as already muted. A source without a
// UUID could not be found again to give it back, so it is left out.
MuteSelection selectMutes(std::span<const WalkedSource> walk, const KeptSources &kept = {});

// A source in OBS as it is now.
struct SourceState {
	std::string name;
	bool muted = false;
};

// The names and mutes of the sources in OBS, by UUID.
class ProgramSources {
public:
	ProgramSources() = default;
	virtual ~ProgramSources() = default;

	ProgramSources(const ProgramSources &) = delete;
	ProgramSources &operator=(const ProgramSources &) = delete;
	ProgramSources(ProgramSources &&) = delete;
	ProgramSources &operator=(ProgramSources &&) = delete;

	// Empty when the source is gone. One removed from OBS is gone, even while someone still
	// holds a reference to it. Short of memory, the name may be left empty, but not the
	// state: a source taken for gone is not given back.
	virtual std::optional<SourceState> state(const std::string &uuid) noexcept = 0;
	// OBS signals the change before this returns, and whoever listens may call back into
	// the ProgramMute that asked for it.
	virtual void setMuted(const std::string &uuid, bool muted) noexcept = 0;
};

// A source muted by Tapeloop, as saved with the scene collection: OBS keeps each of the two
// strings in a field of its own, so they are written and read as they are. The name finds
// the source when its UUID is gone.
struct MuteJournalEntry {
	std::string uuid;
	std::string name;

	bool operator==(const MuteJournalEntry &) const = default;
};

// The journal in the entries read from a collection's file, which anyone can edit; a string
// missing there is empty here. Entries with neither string are left out. Of those with the
// same UUID the first one stays, with the first name any of them has, and of those with
// only a name, one for each name. What ProgramMute::journal() gives comes out unchanged.
std::vector<MuteJournalEntry> decodeMuteJournal(std::span<const MuteJournalEntry> saved);

// Mutes the program of one scene collection while a replay plays its own sound, and gives
// it back. Not thread safe: a change signaled on another thread has to be brought to the
// thread that makes the other calls.
//
// Whoever uses it listens to the mute of every source in the walks it passes, not only of
// those it is asked to mute: a copy found muted can be held too. The changes that were not
// made here are told with changedOutside() as soon as they reach that thread. Of those of
// one source that wait together only the last is told, in the order of those last ones: an
// older one could be made again over it. A change whose call threw is told again. A walk is
// made first, and every change signaled by then, on whatever thread, is told right before the
// start(), walkAgain() or restore() that takes it. None goes between the start of a save and
// saved(): OBS writes the sources before it asks for the journal, and a source handed back in
// between would be muted in the file with nothing there to say who did it.
//
// start(), walkAgain(), load(), journal() and changedOutside() can throw std::bad_alloc.
// What listens to a mute has to catch it, since setMuted() lets nothing through. An airing
// has begun even if its start() throws, and the next walk does what that one could not.
class ProgramMute {
public:
	explicit ProgramMute(ProgramSources &sources) : sources_(sources) {}
	~ProgramMute() = default;

	ProgramMute(const ProgramMute &) = delete;
	ProgramMute &operator=(const ProgramMute &) = delete;
	ProgramMute(ProgramMute &&) = delete;
	ProgramMute &operator=(ProgramMute &&) = delete;

	// A replay goes on air over the program of this walk, which mutes all of it but what the
	// list keeps, found among the sources of the collection as matchKeptSources() does. If
	// one is on air already, this is another walk of the same airing, and that goes on
	// keeping what it began with: a list changed meanwhile neither mutes nor opens anything
	// in the middle of a replay.
	//
	// Until there is memory to match the list nothing is muted, or what it keeps could be.
	// The airing takes the list and the sources with it for that. Without memory to make
	// them there is no call, and so no airing: nothing is muted until start() is called.
	void start(std::span<const WalkedSource> walk, std::vector<KeptSource> &&list = {},
		   std::vector<WalkedSource> &&sources = {});
	// Something went live during the airing. Coming late, off air, it mutes nothing, and
	// gives back the copies of what the airing had muted.
	void walkAgain(std::span<const WalkedSource> walk);
	// Someone else set the mute of a source, to whatever value: it is theirs until the
	// airing ends and the program is given back. The exception is a source they unmuted that
	// is muted now by a mute set here, which came later and has to be given back. A change
	// that giving the program back came over is made again with setMuted(), whose signal is
	// not to be told either.
	void changedOutside(const std::string &uuid, bool muted);
	// Ends the airing. The walk is of the program as it is now, for the copies that no walk
	// has met, and empty when there is no program to walk. Every way off air calls it, so it
	// can come more than once. True while the collection's file has mutes of Tapeloop's in
	// it, which takes a save to undo.
	bool restore(std::span<const WalkedSource> walk);

	// A scene collection was loaded, with these entries in its file and these sources, each
	// once. What was held in the one before is forgotten, since its sources are gone. Of
	// what the journal names, the public inputs still muted are given back: the one with
	// the UUID or, when no source has it, the only one with the name. True as restore()
	// says it, which is whenever the file's journal had anything. Out of memory it throws
	// before giving anything back, and can be called again. Until it returns nothing is to
	// be saved, since the journal would be empty with the sources still muted.
	bool load(std::span<const MuteJournalEntry> saved, std::span<const WalkedSource> sources);
	// For when the scene collection goes: nothing is given back, since its sources are gone.
	void forget() noexcept;

	// What a save has to write: the public sources held muted now, with the names they have
	// now. One that is gone has no name, or another source that took it could be taken for
	// this one; undoing its removal brings it back with its UUID.
	std::vector<MuteJournalEntry> journal() const;
	// The collection was saved with the journal as it is now.
	void saved();
	// Whether the source is muted here and still to be given back.
	bool holds(const std::string &uuid) const noexcept { return held_.contains(uuid); }

private:
	struct MutedSource {
		bool isPrivate = false;
		// Every name a public one was seen with, since a copy has the one of when it was
		// made.
		std::set<std::string> names;
		// What its mute was last set to here since it was given back. Empty while it is
		// held, and once the user is seen to have changed it after that.
		std::optional<bool> setSince;
	};

	// The list of an airing, with the sources there were when it began.
	struct UnmatchedList {
		std::vector<KeptSource> list;
		std::vector<WalkedSource> sources;
	};

	void mute(std::span<const WalkedSource> walk);
	void matchList();
	void noteOtherInputs(std::span<const WalkedSource> sources, const KeptSources &kept);
	void lookAtKept(std::span<const WalkedSource> walk);
	void adoptCopies(std::span<const WalkedSource> alreadyMuted);
	void giveBackKept(std::span<const WalkedSource> alreadyMuted);
	void hold(const std::string &uuid, const std::string &name, bool isPrivate);
	void handToUser(const std::string &uuid);
	void giveBack();
	void giveBack(std::set<std::string>::node_type held, const SourceState &state);

	ProgramSources &sources_;
	bool airing_ = false;
	// Until what the airing keeps is known.
	std::optional<UnmatchedList> unmatched_;
	// What the airing keeps, or the last one kept.
	KeptSources kept_;
	std::set<std::string> otherInputs_;
	// What Tapeloop muted since the airing started, by UUID, also when it is no longer held.
	std::map<std::string, MutedSource> muted_;
	// The ones of muted_ that are still to be given back.
	std::set<std::string> held_;
	// The sources that are the user's until the next airing.
	std::set<std::string> users_;
	bool mutesInFile_ = false;
};

} // namespace tapeloop
