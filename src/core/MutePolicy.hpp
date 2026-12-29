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
#include <utility>
#include <vector>

namespace tapeloop {

enum class AirMoment { WayInStarts, WayBackStarts };

struct ProgramMuteRules {
	static constexpr AirMoment kMuteAt = AirMoment::WayInStarts;
	static constexpr AirMoment kRestoreAt = AirMoment::WayBackStarts;
	static constexpr std::chrono::milliseconds kFade{0};
	static constexpr bool kMuteLaterSources = true;
	// A source that the replay's own composition also shows is silenced there too: OBS has
	// one mute per source.
	static constexpr bool kMuteSharedSources = true;
};

// As the source was when the program, or a loaded collection, was walked.
struct WalkedSource {
	std::string uuid;
	std::string name;
	// OBS does not save private sources with the scene collection.
	bool isPrivate = false;
	bool input = false;
	// OBS_SOURCE_AUDIO and OBS_SOURCE_COMPOSITE.
	bool audio = false;
	bool composite = false;
	// OBS's bits, one for each track.
	uint32_t mixers = 0;
	bool monitorOnly = false;
	bool muted = false;
	// OBS's id of its type, which a copy has too.
	std::string kind;
	// The UUID of the public source that a private one is a copy of, as far as can be told:
	// OBS keeps no record of it.
	std::string copyOf;

	bool operator==(const WalkedSource &) const = default;
};

// Scenes and transitions do not: they only pass on the sound of others.
bool soundsUnlessMuted(const WalkedSource &source) noexcept;

// Each source once, in the order it was first met.
struct MuteSelection {
	// Private ones too, though they have no place in a journal that is saved.
	std::vector<WalkedSource> toMute;
	// Whether or not it would sound.
	std::vector<WalkedSource> alreadyMuted;
};

MuteSelection selectMutes(std::span<const WalkedSource> walk);

struct SourceState {
	std::string name;
	// As WalkedSource has them.
	std::string kind;
	bool isPrivate = false;
	bool muted = false;
};

class ProgramSources {
public:
	ProgramSources() = default;
	virtual ~ProgramSources() = default;

	ProgramSources(const ProgramSources &) = delete;
	ProgramSources &operator=(const ProgramSources &) = delete;
	ProgramSources(ProgramSources &&) = delete;
	ProgramSources &operator=(ProgramSources &&) = delete;

	// Empty when the source is gone, as one removed from OBS is even while someone still
	// holds it. Short of memory, the name and the type may be left empty, but not the state:
	// a source taken for gone is not given back.
	virtual std::optional<SourceState> state(const std::string &uuid) noexcept = 0;
	// OBS signals the change before this returns, and whoever listens may call back into
	// the ProgramMute that asked for it.
	virtual void setMuted(const std::string &uuid, bool muted) noexcept = 0;
};

// As saved with the scene collection. The name finds the source when its UUID is gone.
struct MuteJournalEntry {
	std::string uuid;
	std::string name;

	bool operator==(const MuteJournalEntry &) const = default;
};

// The entries come from a file that anyone can edit. What ProgramMute::journal() gives comes
// out unchanged.
std::vector<MuteJournalEntry> decodeMuteJournal(std::span<const MuteJournalEntry> saved);

// Mutes the program while a replay plays its own sound, and gives it back. Not thread safe.
//
// The caller listens to the mute of every source in its walks, since a copy found muted can be
// held too, and tells the changes not made here with changedOutside(), again if that throws.
// Of those of one source that wait it tells only the last, in the order of those last ones: an
// older one could be made again over it. A walk is made first, and what was signaled by then is
// told right before the start(), resume(), walkAgain() or restore() that takes it, and before
// a leaveMuted(). Nothing is told between the start of a save and saved(), since OBS has
// written the sources by then.
//
// start(), resume(), walkAgain(), leaveMuted(), load(), journal() and changedOutside() can
// throw std::bad_alloc. What listens to a mute has to catch it, since setMuted() lets nothing
// through.
class ProgramMute {
public:
	explicit ProgramMute(ProgramSources &sources) noexcept : sources_(sources) {}
	~ProgramMute() = default;

	ProgramMute(const ProgramMute &) = delete;
	ProgramMute &operator=(const ProgramMute &) = delete;
	ProgramMute(ProgramMute &&) = delete;
	ProgramMute &operator=(ProgramMute &&) = delete;

	// With a replay on air already, this is another walk of the same airing.
	void start(std::span<const WalkedSource> walk);
	// The replay of the last start() is heard again after a restore(). What the user did to a
	// source while it was heard stays, and one they open in between is muted as any other. What
	// was left muted is held again, with its mark, if they have not touched it since.
	void resume(std::span<const WalkedSource> walk);
	// Coming late, off air, it mutes nothing, and gives back the copies of what the airing
	// had muted.
	void walkAgain(std::span<const WalkedSource> walk);
	// The source is the user's until the next start(), or until leaveMuted() mutes it again, but
	// for one they unmuted before a mute set here, which has to be given back, and for one they
	// unmute with the program given back. A change that giving the program back came over is made
	// again with setMuted(), whose signal is not to be told either.
	void changedOutside(const std::string &uuid, bool muted);
	// Sets whether the source is left muted when the airing ends. The UUID is the one that
	// originalOf() gives, and covers its copies, those of later walks too. Does nothing off
	// air, or to mark what is not held. True when something changed, which can be what a save
	// has to write.
	//
	// Marked, the source is muted at once, also when the user had opened it. The user opening it
	// takes the mark away, from its copies too, and muting it again gives it back. Opening one
	// of the copies takes it away only when no other is held or was left muted.
	bool leaveMuted(const std::string &original, bool leave);
	// The walk is of the program as it is now, for the copies that none has met, and can be
	// empty. Can come more than once. True while the collection's file has mutes of Tapeloop's
	// in it, which takes a save to undo.
	bool restore(std::span<const WalkedSource> walk);

	// Gives back what the file of a loaded collection names, among its sources, each once.
	// What was held in the one before is forgotten, since its sources are gone. True as
	// restore() says it. Out of memory it throws before giving anything back, and can be
	// called again. Until it returns nothing is to be saved, since the journal would be empty
	// with the sources still muted.
	bool load(std::span<const MuteJournalEntry> saved, std::span<const WalkedSource> sources);
	// Gives nothing back, since the sources are gone with their scene collection.
	void forget() noexcept;

	// What a save has to write: the public sources that are to be given back.
	std::vector<MuteJournalEntry> journal() const;
	// With the journal as it is now.
	void saved();
	// Since the last save the user has opened a source that was to be left muted, or muted it
	// again, so the file may not have it as they left it.
	bool marksChanged() const noexcept { return marksChanged_; }
	// Also when it is to be left muted.
	bool holds(const std::string &uuid) const noexcept { return held_.contains(uuid); }
	bool leavesMuted(const std::string &uuid) const noexcept;
	// Its own UUID when it is no copy, or when that cannot be told. Copies of the same source
	// that cannot be told either have that of one of them.
	const std::string &originalOf(const std::string &uuid) const noexcept;

private:
	struct MutedSource {
		bool isPrivate = false;
		std::string kind;
		// As originalOf() gives it.
		std::string original;
		// Every name it was seen with, since a copy has the one of when it was made.
		std::set<std::string> names;
		// What its mute was last set to here since it was given back. Empty while it is
		// held, and once the user is seen to have changed it after that.
		std::optional<bool> setSince;
		// Its airing is over, and the user has not touched it since.
		bool leftMuted = false;
	};

	void mute(std::span<const WalkedSource> walk);
	void adoptCopies(std::span<const WalkedSource> alreadyMuted);
	std::string findOriginal(const WalkedSource &source) const;
	void hold(const WalkedSource &source, const std::string &name);
	void handToUser(const std::string &uuid, bool muted);
	void handOverMarked() noexcept;
	void leaveToUser(std::set<std::string>::node_type uuid) noexcept;
	void giveBack();

	ProgramSources &sources_;
	bool airing_ = false;
	// What was muted here since the airing started, by UUID, also when it is no longer held.
	std::map<std::string, MutedSource> muted_;
	// By type and name.
	std::map<std::pair<std::string, std::string>, std::set<std::string>> originals_;
	// The ones of muted_ that are still to be given back, or to be left muted.
	std::set<std::string> held_;
	// The user's until the next start(), or until they mark one that they opened.
	std::set<std::string> users_;
	// By the UUID of the original. Once the airing is over they are of use only for a copy that
	// a later walk meets, and for a resume().
	std::set<std::string> marked_;
	// The marks that an opening took away. Moving one from set to set takes no memory, so what
	// listens to a mute cannot lose it.
	std::set<std::string> opened_;
	bool marksChanged_ = false;
	bool mutesInFile_ = false;
};

} // namespace tapeloop
