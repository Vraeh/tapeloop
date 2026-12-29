// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "core/MutePolicy.hpp"

#include "AllocationCounter.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <functional>
#include <map>
#include <new>
#include <optional>
#include <string>
#include <utility>
#include <vector>

using tapeloop::AirMoment;
using tapeloop::decodeMuteJournal;
using tapeloop::MuteJournalEntry;
using tapeloop::MuteSelection;
using tapeloop::ProgramMute;
using tapeloop::ProgramMuteRules;
using tapeloop::ProgramSources;
using tapeloop::selectMutes;
using tapeloop::soundsUnlessMuted;
using tapeloop::SourceState;
using tapeloop::WalkedSource;
using tapeloop::test::AllocationFailure;
using tapeloop::test::kAllocationFailures;
using namespace std::chrono_literals;

namespace {

// A public input on every track, as OBS saves one that nobody changed.
WalkedSource audibleInput(const std::string &uuid)
{
	WalkedSource source;
	source.uuid = uuid;
	source.name = "name of " + uuid;
	source.input = true;
	source.audio = true;
	source.mixers = 0x3F;
	return source;
}

WalkedSource privateInput(const std::string &uuid, const std::string &name)
{
	WalkedSource source = audibleInput(uuid);
	source.name = name;
	source.isPrivate = true;
	return source;
}

// As studio mode makes one of a muted source.
WalkedSource mutedCopy(const std::string &uuid, const std::string &name)
{
	WalkedSource source = privateInput(uuid, name);
	source.muted = true;
	return source;
}

// The sources of a collection, which note every mute set by Tapeloop as "+uuid" or "-uuid".
class FakeSources final : public ProgramSources {
public:
	std::optional<SourceState> state(const std::string &uuid) noexcept override
	{
		std::optional<SourceState> state;
		if (const auto source = sources_.find(uuid); source != sources_.end()) {
			const WalkedSource &facts = source->second;
			state = {.name = {}, .kind = {}, .isPrivate = facts.isPrivate, .muted = facts.muted};
			try {
				state->name = facts.name;
				state->kind = facts.kind;
			} catch (const std::bad_alloc &) {
				state->name.clear();
			}
		}
		if (onRead) {
			onRead(uuid);
		}
		return state;
	}

	void setMuted(const std::string &uuid, bool muted) noexcept override
	{
		if (notesCalls) {
			calls.push_back((muted ? "+" : "-") + uuid);
		}
		if (const auto source = sources_.find(uuid); source != sources_.end()) {
			source->second.muted = muted;
		}
		// As OBS does, with the new value in place and before returning.
		if (onSignal) {
			onSignal(uuid, muted);
		}
	}

	void add(const WalkedSource &source) { sources_[source.uuid] = source; }
	void remove(const std::string &uuid) { sources_.erase(uuid); }
	void rename(const std::string &uuid, const std::string &name) { sources_.at(uuid).name = name; }
	// As the mixer or obs-websocket would.
	void set(const std::string &uuid, bool muted) { sources_.at(uuid).muted = muted; }
	bool isMuted(const std::string &uuid) const { return sources_.at(uuid).muted; }

	std::vector<WalkedSource> walk(const std::vector<std::string> &uuids) const
	{
		std::vector<WalkedSource> met;
		for (const std::string &uuid : uuids) {
			met.push_back(sources_.at(uuid));
		}
		return met;
	}

	std::vector<WalkedSource> all() const
	{
		std::vector<WalkedSource> listed;
		for (const auto &[uuid, source] : sources_) {
			listed.push_back(source);
		}
		return listed;
	}

	std::vector<std::string> takeCalls() { return std::exchange(calls, {}); }

	std::vector<std::string> calls;
	// Noting them takes memory.
	bool notesCalls = true;
	std::function<void(const std::string &uuid, bool muted)> onSignal;
	// What happens on another thread once a source was looked at.
	std::function<void(const std::string &uuid)> onRead;

private:
	std::map<std::string, WalkedSource> sources_;
};

using Calls = std::vector<std::string>;
using Journal = std::vector<MuteJournalEntry>;

MuteJournalEntry entryOf(const std::string &uuid)
{
	return {.uuid = uuid, .name = "name of " + uuid};
}

WalkedSource mutedInput(const std::string &uuid, const std::string &name)
{
	WalkedSource source = audibleInput(uuid);
	source.name = name;
	source.muted = true;
	return source;
}

// A collection just loaded from its file, with whatever the test adds to it.
struct LoadedCollection {
	bool load(const Journal &saved) { return mute.load(saved, sources.all()); }

	FakeSources sources;
	ProgramMute mute{sources};
};

// A collection with four inputs, which sort as a, b, c and d.
struct Program {
	Program()
	{
		for (const char *uuid : {"a", "b", "c", "d"}) {
			sources.add(audibleInput(uuid));
		}
	}

	void changeOutside(const std::string &uuid, bool muted)
	{
		sources.set(uuid, muted);
		mute.changedOutside(uuid, muted);
	}

	FakeSources sources;
	ProgramMute mute{sources};
};

} // namespace

TEST_CASE("the rules cut the program at both ends of the replay and mute all that sounds")
{
	CHECK(ProgramMuteRules::kMuteAt == AirMoment::WayInStarts);
	CHECK(ProgramMuteRules::kRestoreAt == AirMoment::WayBackStarts);
	CHECK(ProgramMuteRules::kFade == 0ms);
	CHECK(ProgramMuteRules::kMuteLaterSources);
	CHECK(ProgramMuteRules::kMuteSharedSources);
}

TEST_CASE("an empty walk mutes nothing")
{
	const MuteSelection selection = selectMutes({});
	CHECK(selection.toMute.empty());
	CHECK(selection.alreadyMuted.empty());
}

TEST_CASE("every input that sounds in the program is muted, in the order of the walk")
{
	const std::vector<WalkedSource> walk{audibleInput("mic"), audibleInput("camera"), audibleInput("game")};
	const MuteSelection selection = selectMutes(walk);
	CHECK(selection.toMute == walk);
	CHECK(selection.alreadyMuted.empty());
}

TEST_CASE("a source that does not sound in the program by itself is left alone")
{
	WalkedSource source = audibleInput("source");
	REQUIRE(soundsUnlessMuted(source));

	SECTION("a scene or a transition")
	{
		source.input = false;
	}
	SECTION("an input without audio")
	{
		source.audio = false;
	}
	SECTION("an input that mixes others")
	{
		source.composite = true;
	}
	SECTION("on no track")
	{
		source.mixers = 0;
	}
	SECTION("only on bits above the six tracks")
	{
		source.mixers = 0xC0;
	}
	SECTION("only monitored")
	{
		source.monitorOnly = true;
	}

	CHECK_FALSE(soundsUnlessMuted(source));
	const std::vector<WalkedSource> walk{source};
	const MuteSelection selection = selectMutes(walk);
	CHECK(selection.toMute.empty());
	CHECK(selection.alreadyMuted.empty());
}

TEST_CASE("one track is enough to be muted")
{
	for (uint32_t track = 0; track < 6; ++track) {
		CAPTURE(track);
		WalkedSource source = audibleInput("source");
		source.mixers = uint32_t{1} << track;
		const std::vector<WalkedSource> walk{source};
		CHECK(selectMutes(walk).toMute == walk);
	}
}

TEST_CASE("a source already muted is told apart and not muted")
{
	WalkedSource muted = audibleInput("muted");
	muted.muted = true;
	// The user can put it on a track and unmute it during the replay, so it counts too.
	WalkedSource mutedOffTrack = audibleInput("muted off track");
	mutedOffTrack.muted = true;
	mutedOffTrack.mixers = 0;
	const WalkedSource heard = audibleInput("heard");

	const std::vector<WalkedSource> walk{muted, heard, mutedOffTrack};
	const MuteSelection selection = selectMutes(walk);
	CHECK(selection.toMute == std::vector<WalkedSource>{heard});
	CHECK(selection.alreadyMuted == std::vector<WalkedSource>{muted, mutedOffTrack});
}

TEST_CASE("a private source is muted by the same rules and stays marked as private")
{
	WalkedSource copy = audibleInput("copy");
	copy.isPrivate = true;
	WalkedSource silent = audibleInput("silent copy");
	silent.isPrivate = true;
	silent.monitorOnly = true;
	WalkedSource muted = audibleInput("muted copy");
	muted.isPrivate = true;
	muted.muted = true;
	const WalkedSource saved = audibleInput("saved");

	const std::vector<WalkedSource> walk{copy, silent, muted, saved};
	const MuteSelection selection = selectMutes(walk);
	REQUIRE(selection.toMute == std::vector<WalkedSource>{copy, saved});
	CHECK(selection.toMute[0].isPrivate);
	CHECK_FALSE(selection.toMute[1].isPrivate);
	REQUIRE(selection.alreadyMuted == std::vector<WalkedSource>{muted});
	CHECK(selection.alreadyMuted[0].isPrivate);
}

TEST_CASE("a source met more than once is selected once")
{
	const WalkedSource mic = audibleInput("mic");
	const WalkedSource camera = audibleInput("camera");
	WalkedSource muted = audibleInput("muted");
	muted.muted = true;

	const std::vector<WalkedSource> walk{mic, muted, camera, mic, muted, mic};
	const MuteSelection selection = selectMutes(walk);
	CHECK(selection.toMute == std::vector<WalkedSource>{mic, camera});
	CHECK(selection.alreadyMuted == std::vector<WalkedSource>{muted});
}

TEST_CASE("sources with the same name are different sources")
{
	const WalkedSource original = audibleInput("original");
	WalkedSource copy = audibleInput("copy");
	copy.name = original.name;
	copy.isPrivate = true;

	const std::vector<WalkedSource> walk{original, copy};
	CHECK(selectMutes(walk).toMute == walk);
}

TEST_CASE("a source whose mute changes during the walk is the user's")
{
	const WalkedSource heard = audibleInput("mic");
	WalkedSource muted = heard;
	muted.muted = true;

	std::vector<WalkedSource> walk;
	SECTION("muted between two meetings")
	{
		walk = {heard, muted};
	}
	SECTION("unmuted between two meetings")
	{
		walk = {muted, heard};
	}

	const MuteSelection selection = selectMutes(walk);
	CHECK(selection.toMute.empty());
	CHECK(selection.alreadyMuted == std::vector<WalkedSource>{muted});
}

TEST_CASE("a source without a UUID is left out")
{
	WalkedSource muted = audibleInput("");
	muted.muted = true;
	const WalkedSource mic = audibleInput("mic");

	const std::vector<WalkedSource> walk{audibleInput(""), mic, muted};
	const MuteSelection selection = selectMutes(walk);
	CHECK(selection.toMute == std::vector<WalkedSource>{mic});
	CHECK(selection.alreadyMuted.empty());
}

TEST_CASE("an airing mutes the program and gives it back")
{
	Program program;
	program.mute.start(program.sources.walk({"a", "b"}));
	CHECK(program.sources.takeCalls() == Calls{"+a", "+b"});
	CHECK(program.mute.journal() == Journal{entryOf("a"), entryOf("b")});

	program.mute.restore({});
	CHECK(program.sources.takeCalls() == Calls{"-a", "-b"});
	CHECK(program.mute.journal().empty());
}

TEST_CASE("the journal has a source before it is muted")
{
	Program program;
	std::vector<Journal> journals;
	program.sources.onSignal = [&](const std::string &, bool muted) {
		if (muted) {
			journals.push_back(program.mute.journal());
		}
	};
	program.mute.start(program.sources.walk({"a", "b"}));
	CHECK(journals == std::vector<Journal>{{entryOf("a")}, {entryOf("a"), entryOf("b")}});
}

TEST_CASE("what the user had muted stays muted after the replay")
{
	Program program;
	program.sources.set("a", true);
	program.mute.start(program.sources.walk({"a", "b"}));
	CHECK(program.mute.journal() == Journal{entryOf("b")});
	program.mute.restore({});
	CHECK(program.sources.calls == Calls{"+b", "-b"});
	CHECK(program.sources.isMuted("a"));
}

TEST_CASE("a restore can come twice")
{
	Program program;
	program.mute.start(program.sources.walk({"a", "b"}));
	program.sources.takeCalls();

	SECTION("the second finds nothing to do")
	{
		program.mute.restore({});
		program.sources.takeCalls();
		program.mute.restore({});
		CHECK(program.sources.calls.empty());
	}
	SECTION("what the user mutes in between stays muted")
	{
		program.mute.restore({});
		program.changeOutside("a", true);
		program.sources.takeCalls();
		program.mute.restore({});
		CHECK(program.sources.calls.empty());
		CHECK(program.sources.isMuted("a"));
	}
	SECTION("the second comes from inside the first")
	{
		program.sources.onSignal = [&](const std::string &, bool) {
			program.mute.restore({});
		};
		program.mute.restore({});
		CHECK(program.sources.calls == Calls{"-a", "-b"});
	}
	CHECK(program.mute.journal().empty());
}

TEST_CASE("a restore before any airing does nothing")
{
	Program program;
	CHECK_FALSE(program.mute.restore({}));
	CHECK(program.sources.calls.empty());
}

TEST_CASE("a restore leaves alone what is gone or no longer muted")
{
	Program program;
	program.mute.start(program.sources.walk({"a", "b", "c"}));
	program.sources.takeCalls();
	program.sources.remove("a");
	program.sources.set("b", false);
	program.mute.restore({});
	CHECK(program.sources.calls == Calls{"-c"});
	CHECK(program.mute.journal().empty());
}

TEST_CASE("a source that comes back during the airing is given back")
{
	Program program;
	program.mute.start(program.sources.walk({"a"}));
	program.sources.remove("a");
	program.mute.walkAgain(program.sources.walk({"b"}));

	// As OBS recreates it when its removal is undone.
	WalkedSource again = audibleInput("a");
	again.muted = true;
	program.sources.add(again);
	program.mute.restore({});
	CHECK_FALSE(program.sources.isMuted("a"));
	CHECK_FALSE(program.sources.isMuted("b"));
}

TEST_CASE("a source gone since the walk is not journaled")
{
	Program program;
	const std::vector<WalkedSource> walk = program.sources.walk({"a", "b"});
	program.sources.remove("a");
	program.mute.start(walk);
	CHECK(program.sources.calls == Calls{"+b"});
	CHECK(program.mute.journal() == Journal{entryOf("b")});
}

TEST_CASE("a source muted since the walk is the user's")
{
	Program program;
	const std::vector<WalkedSource> walk = program.sources.walk({"a", "b"});
	program.sources.set("a", true);
	program.mute.start(walk);
	CHECK(program.mute.journal() == Journal{entryOf("b")});

	program.sources.set("a", false);
	program.mute.walkAgain(program.sources.walk({"a", "b"}));
	program.mute.restore({});
	CHECK(program.sources.calls == Calls{"+b", "-b"});
}

TEST_CASE("a change from outside hands the source back for the whole airing")
{
	Program program;
	program.mute.start(program.sources.walk({"a", "b"}));
	program.sources.takeCalls();

	bool leftMuted = false;
	SECTION("unmuted")
	{
		program.changeOutside("a", false);
	}
	SECTION("set to the value it had")
	{
		program.changeOutside("a", true);
		leftMuted = true;
	}
	SECTION("unmuted and muted again")
	{
		program.changeOutside("a", false);
		program.changeOutside("a", true);
		leftMuted = true;
	}
	SECTION("muted and unmuted, with a walk in between")
	{
		program.changeOutside("a", true);
		program.mute.walkAgain(program.sources.walk({"a", "b"}));
		program.changeOutside("a", false);
	}

	CHECK(program.mute.journal() == Journal{entryOf("b")});
	program.mute.walkAgain(program.sources.walk({"a", "b"}));
	CHECK(program.mute.journal() == Journal{entryOf("b")});
	CHECK(program.sources.calls.empty());
	program.mute.restore({});
	CHECK(program.sources.calls == Calls{"-b"});
	CHECK(program.sources.isMuted("a") == leftMuted);
}

TEST_CASE("a source changed from outside before a walk met it is not muted")
{
	Program program;
	program.mute.start(program.sources.walk({"a"}));
	program.changeOutside("b", false);
	program.mute.walkAgain(program.sources.walk({"a", "b"}));
	CHECK(program.sources.calls == Calls{"+a"});
}

TEST_CASE("a held source that a walk finds unmuted is handed back")
{
	// The change was made on another thread and its notice is still on the way.
	Program program;
	program.mute.start(program.sources.walk({"a"}));
	program.sources.set("a", false);
	program.mute.walkAgain(program.sources.walk({"a"}));
	CHECK(program.mute.journal().empty());
	program.mute.walkAgain(program.sources.walk({"a"}));
	CHECK(program.sources.calls == Calls{"+a"});
}

TEST_CASE("a change told after a mute that overwrote it does not keep the source muted")
{
	Program program;

	SECTION("unmuted before the mute, as it was")
	{
		program.mute.start(program.sources.walk({"a"}));
		program.mute.changedOutside("a", false);
	}
	SECTION("muted and unmuted before the mute")
	{
		program.mute.start(program.sources.walk({"a"}));
		program.mute.changedOutside("a", true);
		program.mute.changedOutside("a", false);
	}
	SECTION("unmuted before the mute, and told after its removal")
	{
		program.mute.start(program.sources.walk({"a"}));
		program.sources.remove("a");
		program.mute.changedOutside("a", false);
		program.sources.add(mutedInput("a", "name of a"));
	}
	SECTION("of a copy that was adopted")
	{
		program.mute.start(program.sources.walk({"a"}));
		program.sources.add(mutedCopy("copy", "name of a"));
		program.mute.walkAgain(program.sources.walk({"copy"}));
		program.mute.changedOutside("copy", false);
		program.mute.restore({});
		CHECK_FALSE(program.sources.isMuted("copy"));
	}
	program.mute.restore({});
	CHECK_FALSE(program.sources.isMuted("a"));
}

TEST_CASE("a change to a source already given back is kept for the replay that cut in")
{
	Program program;
	program.mute.start(program.sources.walk({"a", "b"}));
	program.sources.onSignal = [&](const std::string &, bool) {
		program.sources.onSignal = nullptr;
		program.mute.start(program.sources.walk({"b"}));
	};
	program.mute.restore({});
	program.sources.takeCalls();

	program.sources.remove("a");
	program.mute.changedOutside("a", false);
	program.sources.add(audibleInput("a"));
	program.mute.walkAgain(program.sources.walk({"a", "b"}));
	CHECK(program.sources.calls.empty());
}

TEST_CASE("changes told after the replay hold nothing for the next one")
{
	Program program;
	program.mute.start(program.sources.walk({"a"}));
	program.mute.restore({});
	program.sources.remove("a");
	program.mute.changedOutside("a", true);
	program.mute.changedOutside("a", false);
	program.sources.add(audibleInput("a"));
	program.sources.takeCalls();
	CHECK(program.mute.journal().empty());
	program.mute.start(program.sources.walk({"a"}));
	CHECK(program.sources.calls == Calls{"+a"});
}

TEST_CASE("a source the user took back after the replay is not held again")
{
	Program program;
	program.mute.start(program.sources.walk({"a"}));
	program.mute.restore({});
	program.sources.set("a", true);
	program.mute.changedOutside("a", true);
	program.sources.set("a", false);
	program.sources.set("a", true);
	program.sources.takeCalls();
	program.mute.changedOutside("a", false);
	// A save that came now would have the next load open it.
	CHECK(program.mute.journal().empty());
	program.mute.changedOutside("a", true);
	CHECK(program.mute.journal().empty());
	CHECK(program.sources.calls.empty());
}

TEST_CASE("a mute the user sets just before the one of the replay stays")
{
	// On another thread, once the source was found unmuted.
	Program program;
	program.sources.onRead = [&](const std::string &) {
		program.sources.onRead = nullptr;
		program.sources.set("a", true);
	};
	program.mute.start(program.sources.walk({"a", "b"}));
	CHECK(program.sources.takeCalls() == Calls{"+a", "+b"});
	SECTION("told once")
	{
		program.mute.changedOutside("a", true);
	}
	SECTION("told after an older change")
	{
		program.mute.changedOutside("a", false);
		program.mute.changedOutside("a", true);
	}
	CHECK(program.mute.journal() == Journal{entryOf("b")});
	program.mute.restore({});
	CHECK(program.sources.calls == Calls{"-b"});
}

TEST_CASE("a change told while the program is given back does not stop it")
{
	Program program;
	program.mute.start(program.sources.walk({"a", "b"}));
	program.sources.onSignal = [&](const std::string &uuid, bool) {
		if (uuid == "a") {
			program.mute.changedOutside("b", false);
		}
	};
	program.mute.restore({});
	CHECK_FALSE(program.sources.isMuted("b"));
}

TEST_CASE("a mute the user sets while the program is given back comes back when told")
{
	// On another thread, between the notices told before the restore and the unmute.
	Program program;
	std::vector<WalkedSource> walk = program.sources.walk({"a", "b"});
	program.mute.start(walk);

	SECTION("set before the last walk reads it")
	{
		program.sources.set("a", true);
		walk = program.sources.walk({"a", "b"});
		program.mute.restore(walk);
	}
	SECTION("set after the last walk read it")
	{
		walk = program.sources.walk({"a", "b"});
		program.sources.onRead = [&](const std::string &uuid) {
			program.sources.set(uuid, true);
		};
		program.mute.restore(walk);
		program.sources.onRead = nullptr;
	}
	SECTION("while a load gives it back")
	{
		program.mute.load(program.mute.journal(), program.sources.walk({"a", "b"}));
	}
	SECTION("on a source of a replay that went on with another")
	{
		program.sources.onSignal = [&](const std::string &, bool) {
			program.sources.onSignal = nullptr;
			program.mute.start(program.sources.walk({"b"}));
		};
		program.mute.restore(walk);
	}
	program.sources.takeCalls();

	program.mute.changedOutside("a", true);
	CHECK(program.sources.takeCalls() == Calls{"+a"});
	// It is the user's, and nothing of Tapeloop's to give back or to write down.
	for (const MuteJournalEntry &entry : program.mute.journal()) {
		CHECK(entry.uuid != "a");
	}
	program.mute.restore(program.sources.walk({"a", "b"}));
	CHECK(program.sources.isMuted("a"));
	CHECK_FALSE(program.sources.isMuted("b"));
}

TEST_CASE("of several changes overwritten by the give back the last one stays")
{
	Program program;
	const auto tell = [&](const std::vector<bool> &changes) {
		for (const bool muted : changes) {
			program.mute.changedOutside("a", muted);
		}
	};
	program.mute.start(program.sources.walk({"a"}));
	program.mute.restore({});
	program.sources.takeCalls();

	SECTION("a mute that they undid")
	{
		tell({true, false});
		CHECK_FALSE(program.sources.isMuted("a"));
	}
	SECTION("a mute after an unmute")
	{
		tell({false, true});
		CHECK(program.sources.isMuted("a"));
	}
	SECTION("a mute that they undid and set again")
	{
		tell({true, false, true});
		CHECK(program.sources.isMuted("a"));
	}
	SECTION("a mute that they undid, told in the next airing")
	{
		program.mute.start(program.sources.walk({"b"}));
		tell({true, false});
		program.mute.restore({});
		CHECK_FALSE(program.sources.isMuted("a"));
	}
}

TEST_CASE("of the changes that wait together the last one is enough")
{
	Program program;
	SECTION("unmuted at last, before the replay mutes it")
	{
		program.sources.set("a", true);
		program.sources.set("a", false);
		program.mute.start(program.sources.walk({"a"}));
		program.mute.changedOutside("a", false);
		CHECK(program.mute.journal() == Journal{entryOf("a")});
		program.mute.restore({});
		CHECK_FALSE(program.sources.isMuted("a"));
	}
	SECTION("muted at last, before the replay mutes it")
	{
		const auto walk = program.sources.walk({"a"});
		program.sources.onRead = [&](const std::string &) {
			program.sources.onRead = nullptr;
			program.sources.set("a", false);
			program.sources.set("a", true);
		};
		program.mute.start(walk);
		program.mute.changedOutside("a", true);
		program.mute.restore({});
		CHECK(program.sources.isMuted("a"));
	}
}

TEST_CASE("a mute overwritten by the give back can be told from inside it")
{
	Program program;
	program.mute.start(program.sources.walk({"a", "b"}));
	program.sources.onSignal = [&](const std::string &uuid, bool muted) {
		if (uuid == "a" && !muted) {
			program.mute.changedOutside("a", true);
			program.mute.changedOutside("b", true);
		}
	};
	program.mute.restore({});
	// The other was still held, and is not opened at all.
	CHECK(program.sources.calls == Calls{"+a", "+b", "-a", "+a"});
}

TEST_CASE("a change can be told from inside the making again of the one before")
{
	Program program;
	program.mute.start(program.sources.walk({"a"}));
	program.mute.restore({});
	program.sources.takeCalls();
	program.sources.onSignal = [&](const std::string &, bool) {
		program.sources.onSignal = nullptr;
		program.mute.changedOutside("a", false);
	};
	program.mute.changedOutside("a", true);
	CHECK(program.sources.calls == Calls{"+a", "-a"});
}

TEST_CASE("a copy the user mutes while it is given back stays muted")
{
	Program program;
	program.mute.start(program.sources.walk({"a"}));
	program.sources.add(mutedCopy("copy", "name of a"));
	program.mute.restore(program.sources.walk({"a", "copy"}));
	REQUIRE_FALSE(program.sources.isMuted("copy"));
	program.mute.changedOutside("copy", true);
	program.mute.walkAgain(program.sources.walk({"a", "copy"}));
	CHECK(program.sources.isMuted("copy"));
}

TEST_CASE("what the user sets after the replay is left as it is")
{
	Program program;
	program.mute.start(program.sources.walk({"a", "b"}));
	program.mute.restore({});
	program.sources.takeCalls();

	SECTION("one change at a time")
	{
		for (const bool muted : {true, false, false, true, true, false}) {
			program.changeOutside("a", muted);
		}
	}
	SECTION("unmuted and muted again before either is told")
	{
		// Making the first one again would open a source that they want muted.
		program.sources.set("a", true);
		program.mute.changedOutside("a", false);
		program.mute.changedOutside("a", true);
	}
	SECTION("muted and unmuted again, after a change that was told")
	{
		program.changeOutside("a", true);
		program.sources.set("a", false);
		program.mute.changedOutside("a", true);
		program.mute.changedOutside("a", false);
	}
	SECTION("after the replay had put a mute of theirs back")
	{
		program.mute.changedOutside("a", true);
		REQUIRE(program.sources.takeCalls() == Calls{"+a"});
		program.changeOutside("a", false);
		program.sources.set("a", true);
		program.mute.changedOutside("a", false);
		program.mute.changedOutside("a", true);
	}
	SECTION("removed before it is told")
	{
		program.sources.remove("a");
		program.mute.changedOutside("a", true);
	}
	SECTION("one that they had opened during the replay")
	{
		program.mute.start(program.sources.walk({"a", "b"}));
		program.changeOutside("a", false);
		program.mute.restore({});
		program.sources.takeCalls();
		program.mute.changedOutside("a", true);
		program.mute.changedOutside("a", false);
	}
	CHECK(program.sources.calls.empty());
}

TEST_CASE("a mute of the next airing is given back whatever was told of the last one")
{
	Program program;
	program.mute.start(program.sources.walk({"a", "b"}));
	program.sources.onSignal = [&](const std::string &, bool) {
		program.sources.onSignal = nullptr;
		program.mute.start(program.sources.walk({"a", "b"}));
	};
	program.mute.restore({});
	REQUIRE(program.sources.isMuted("a"));
	program.sources.takeCalls();

	// Set before the mute of now, which came over it.
	program.mute.changedOutside("a", false);
	CHECK(program.sources.takeCalls().empty());
	CHECK(program.mute.journal() == Journal{entryOf("a"), entryOf("b")});
	program.mute.restore({});
	CHECK(program.sources.calls == Calls{"-a", "-b"});
}

TEST_CASE("changes of a source never muted here are only noted")
{
	Program program;
	program.mute.start(program.sources.walk({"a"}));
	program.sources.add(mutedInput("b", "name of b"));
	program.mute.changedOutside("b", true);
	program.mute.changedOutside("b", false);
	CHECK(program.mute.journal() == Journal{entryOf("a")});
	program.mute.saved();
	program.mute.restore(program.sources.walk({"a", "b"}));
	CHECK(program.sources.isMuted("b"));
}

TEST_CASE("what goes live during the airing is muted and given back")
{
	Program program;
	program.mute.start(program.sources.walk({"a"}));
	program.mute.walkAgain(program.sources.walk({"a", "b"}));
	program.mute.walkAgain(program.sources.walk({"b", "c"}));
	CHECK(program.sources.takeCalls() == Calls{"+a", "+b", "+c"});
	CHECK(program.mute.journal() == Journal{entryOf("a"), entryOf("b"), entryOf("c")});
	program.mute.restore({});
	CHECK(program.sources.calls == Calls{"-a", "-b", "-c"});
}

TEST_CASE("a source found muted stays the user's for the whole airing")
{
	Program program;
	program.sources.set("a", true);
	program.sources.set("b", true);
	program.mute.start(program.sources.walk({"a"}));
	program.mute.walkAgain(program.sources.walk({"a", "b"}));
	program.sources.set("a", false);
	program.sources.set("b", false);
	program.mute.walkAgain(program.sources.walk({"a", "b"}));
	program.mute.restore({});
	CHECK(program.sources.calls.empty());

	// The next replay is another matter.
	program.mute.start(program.sources.walk({"a", "b"}));
	CHECK(program.sources.calls == Calls{"+a", "+b"});
}

TEST_CASE("a walk off air mutes nothing")
{
	Program program;
	program.mute.walkAgain(program.sources.walk({"a"}));
	program.mute.start(program.sources.walk({"b"}));
	program.mute.restore({});
	program.sources.takeCalls();
	program.mute.walkAgain(program.sources.walk({"a", "b"}));
	CHECK(program.sources.calls.empty());
	CHECK(program.mute.journal().empty());
}

TEST_CASE("a start during an airing goes on with it")
{
	Program program;
	program.sources.set("b", true);
	program.mute.start(program.sources.walk({"a", "b"}));
	program.sources.set("b", false);
	program.mute.start(program.sources.walk({"a", "b", "c"}));
	CHECK(program.sources.takeCalls() == Calls{"+a", "+c"});
	program.mute.restore({});
	CHECK(program.sources.calls == Calls{"-a", "-c"});
}

TEST_CASE("a replay heard again mutes the program again")
{
	Program program;
	program.sources.set("c", true);
	program.mute.start(program.sources.walk({"a", "b", "c"}));
	program.mute.restore({});
	CHECK(program.mute.journal().empty());
	program.sources.takeCalls();

	program.mute.resume(program.sources.walk({"a", "b", "c"}));
	CHECK(program.sources.takeCalls() == Calls{"+a", "+b"});
	CHECK(program.mute.journal() == Journal{entryOf("a"), entryOf("b")});
	program.mute.walkAgain(program.sources.walk({"b", "d"}));
	CHECK(program.sources.takeCalls() == Calls{"+d"});
	program.mute.restore({});
	CHECK(program.sources.calls == Calls{"-a", "-b", "-d"});
	CHECK(program.mute.journal().empty());
}

TEST_CASE("a source the user opened stays open when the replay is heard again")
{
	Program program;
	program.mute.start(program.sources.walk({"a", "b"}));
	program.changeOutside("a", false);
	program.mute.restore({});
	program.sources.takeCalls();

	program.mute.resume(program.sources.walk({"a", "b"}));
	program.mute.restore({});
	CHECK(program.sources.takeCalls() == Calls{"+b", "-b"});

	// The next replay is another matter.
	program.mute.start(program.sources.walk({"a", "b"}));
	CHECK(program.sources.calls == Calls{"+a", "+b"});
}

TEST_CASE("what the user does while a replay is not heard counts when it is heard again")
{
	Program program;
	program.sources.set("b", true);
	program.mute.start(program.sources.walk({"a", "b"}));
	program.mute.restore({});
	program.sources.takeCalls();

	SECTION("muted")
	{
		program.changeOutside("a", true);
		program.mute.resume(program.sources.walk({"a", "b"}));
		CHECK_FALSE(program.mute.holds("a"));
		program.mute.restore({});
		CHECK(program.sources.calls.empty());
	}
	SECTION("muted and opened again")
	{
		program.changeOutside("a", true);
		program.changeOutside("a", false);
		program.mute.resume(program.sources.walk({"a", "b"}));
		CHECK(program.sources.calls == Calls{"+a"});
	}
	SECTION("opened, from a mute of theirs")
	{
		program.changeOutside("b", false);
		program.mute.resume(program.sources.walk({"a", "b"}));
		CHECK(program.sources.calls == Calls{"+a", "+b"});
	}
}

TEST_CASE("a source left muted is held again when the replay is heard again")
{
	Program program;
	program.sources.add(privateInput("copy", "name of a"));
	program.mute.start(program.sources.walk({"a", "b", "copy"}));
	REQUIRE(program.mute.leaveMuted("a", true));
	program.mute.restore({});
	REQUIRE_FALSE(program.mute.holds("a"));
	program.sources.takeCalls();

	// Whether or not it is on the program now.
	program.mute.resume(program.sources.walk({"b"}));
	CHECK(program.mute.leavesMuted("a"));
	CHECK(program.mute.leavesMuted("copy"));
	CHECK(program.mute.journal() == Journal{entryOf("b")});
	SECTION("and stays muted")
	{
		program.mute.restore({});
		CHECK(program.sources.calls == Calls{"+b", "-b"});
	}
	SECTION("and its mark can be taken back")
	{
		CHECK(program.mute.leaveMuted("a", false));
		CHECK(program.mute.journal() == Journal{entryOf("a"), entryOf("b")});
		program.mute.restore({});
		CHECK(program.sources.calls == Calls{"+b", "-a", "-b", "-copy"});
	}
	SECTION("each time")
	{
		program.mute.restore({});
		program.mute.resume({});
		CHECK(program.mute.leavesMuted("a"));
		CHECK(program.mute.leavesMuted("copy"));
		program.mute.restore({});
		CHECK(program.sources.calls == Calls{"+b", "-b"});
	}
}

TEST_CASE("a mark lasts for the copies met when the replay is heard again")
{
	Program program;
	program.mute.start(program.sources.walk({"a", "b"}));
	program.mute.leaveMuted("a", true);
	program.mute.restore({});

	SECTION("made before the mark")
	{
		program.sources.add(privateInput("copy", "name of a"));
		program.mute.resume(program.sources.walk({"a", "b", "copy"}));
	}
	SECTION("made while it was not heard")
	{
		program.sources.add(mutedCopy("copy", "name of a"));
		program.mute.resume(program.sources.walk({"a", "b", "copy"}));
	}
	SECTION("with the name that the source no longer has")
	{
		program.sources.add(mutedCopy("copy", "name of a"));
		program.sources.rename("a", "new name");
		program.mute.resume(program.sources.walk({"a", "b", "copy"}));
	}
	SECTION("met by a late walk while it was not heard")
	{
		program.sources.add(mutedCopy("copy", "name of a"));
		program.mute.walkAgain(program.sources.walk({"a", "b", "copy"}));
		CHECK(program.sources.isMuted("copy"));
		program.mute.resume({});
	}
	CHECK(program.mute.leavesMuted("copy"));
	program.mute.restore({});
	CHECK_FALSE(program.sources.isMuted("b"));
	CHECK(program.sources.isMuted("copy"));

	// As long as the source has it.
	program.mute.resume(program.sources.walk({"a", "b", "copy"}));
	program.changeOutside("a", false);
	program.mute.restore({});
	CHECK_FALSE(program.sources.isMuted("copy"));
}

TEST_CASE("a copy of a source left muted, met while the replay is not heard, is held with it again")
{
	Program program;
	program.mute.start(program.sources.walk({"a", "b"}));
	REQUIRE(program.mute.leaveMuted("a", true));
	program.mute.restore({});
	WalkedSource copy = mutedCopy("copy", "name of a");
	SECTION("known by the source it is of")
	{
		copy.copyOf = "a";
	}
	SECTION("known by its name") {}
	program.sources.add(copy);
	program.mute.walkAgain(program.sources.walk({"a", "copy"}));
	CHECK(program.sources.isMuted("copy"));
	program.mute.resume(program.sources.walk({"a", "copy"}));
	CHECK(program.mute.holds("a"));
	CHECK(program.mute.holds("copy"));
	REQUIRE(program.mute.leaveMuted("a", false));
	program.mute.restore(program.sources.walk({"a", "copy"}));
	CHECK_FALSE(program.sources.isMuted("a"));
	CHECK_FALSE(program.sources.isMuted("copy"));
}

TEST_CASE("a source marked after the user opened it is held when the replay is heard again")
{
	Program program;
	program.sources.add(privateInput("copy", "name of a"));
	const std::vector<std::string> onProgram{"a", "b", "copy"};
	program.mute.start(program.sources.walk(onProgram));
	program.changeOutside("a", false);
	REQUIRE(program.mute.leaveMuted("a", true));
	program.mute.restore(program.sources.walk(onProgram));
	CHECK(program.sources.isMuted("a"));
	CHECK(program.sources.isMuted("copy"));
	program.mute.resume(program.sources.walk(onProgram));
	CHECK(program.mute.holds("a"));
	CHECK(program.mute.holds("copy"));
	REQUIRE(program.mute.leaveMuted("a", false));
	program.mute.restore(program.sources.walk(onProgram));
	CHECK_FALSE(program.sources.isMuted("a"));
	CHECK_FALSE(program.sources.isMuted("copy"));
}

TEST_CASE("a marked source opened when the replay is heard again opens with its copies")
{
	Program program;
	WalkedSource copy = privateInput("copy", "name of a");
	copy.copyOf = "a";
	program.sources.add(copy);
	const std::vector<std::string> onProgram{"a", "b", "copy"};
	program.mute.start(program.sources.walk(onProgram));
	REQUIRE(program.mute.leaveMuted("a", true));
	bool leftMuted = false;
	SECTION("after it")
	{
		program.mute.restore(program.sources.walk(onProgram));
		program.mute.resume(program.sources.walk(onProgram));
		program.changeOutside("a", false);
		CHECK_FALSE(program.mute.holds("a"));
		CHECK_FALSE(program.mute.leavesMuted("copy"));
		CHECK(program.mute.marksChanged());
		CHECK(program.mute.journal() == Journal{entryOf("b")});
		SECTION("and stays so") {}
		SECTION("but for the mute they set again")
		{
			program.changeOutside("a", true);
			CHECK(program.mute.leavesMuted("copy"));
			leftMuted = true;
		}
	}
	SECTION("before it")
	{
		program.mute.restore(program.sources.walk(onProgram));
		program.changeOutside("a", false);
		CHECK(program.mute.marksChanged());
		CHECK(program.mute.journal().empty());
		SECTION("and stays so")
		{
			program.mute.resume(program.sources.walk(onProgram));
			CHECK(program.mute.holds("a"));
			CHECK(program.mute.holds("copy"));
			CHECK(program.mute.journal() == Journal{entryOf("a"), entryOf("b")});
		}
		SECTION("but for the mute they set again")
		{
			program.changeOutside("a", true);
			program.mute.resume(program.sources.walk(onProgram));
			CHECK_FALSE(program.mute.holds("a"));
			CHECK(program.mute.leavesMuted("copy"));
			CHECK(program.mute.journal() == Journal{entryOf("b")});
			leftMuted = true;
		}
	}
	SECTION("as it comes, told after it")
	{
		program.mute.restore(program.sources.walk(onProgram));
		const std::vector<WalkedSource> walk = program.sources.walk(onProgram);
		program.sources.set("a", false);
		program.mute.resume(walk);
		program.mute.changedOutside("a", false);
		CHECK_FALSE(program.mute.holds("a"));
	}
	program.mute.restore(program.sources.walk(onProgram));
	CHECK_FALSE(program.sources.isMuted("b"));
	CHECK(program.sources.isMuted("a") == leftMuted);
	CHECK(program.sources.isMuted("copy") == leftMuted);
}

TEST_CASE("a copy the user opens while the replay is not heard stays open and keeps the mark")
{
	Program program;
	program.sources.add(privateInput("copy", "name of a"));
	program.mute.start(program.sources.walk({"a", "copy"}));
	REQUIRE(program.mute.leaveMuted("a", true));
	program.mute.restore({});
	program.changeOutside("copy", false);
	program.mute.resume({});
	CHECK_FALSE(program.mute.holds("copy"));
	program.mute.walkAgain(program.sources.walk({"a", "copy"}));
	CHECK(program.mute.leavesMuted("a"));
	CHECK_FALSE(program.sources.isMuted("copy"));
	program.mute.restore({});
	CHECK(program.sources.isMuted("a"));
	CHECK_FALSE(program.sources.isMuted("copy"));
}

TEST_CASE("a source the user had muted is not Tapeloop's when the replay is heard again")
{
	Program program;
	WalkedSource copy = privateInput("copy", "name of a");
	copy.copyOf = "a";
	program.sources.add(copy);
	const std::vector<std::string> onProgram{"a", "b", "copy"};
	SECTION("before the replay")
	{
		program.sources.set("a", true);
		program.mute.start(program.sources.walk(onProgram));
	}
	SECTION("before its copy was marked")
	{
		program.mute.start(program.sources.walk(onProgram));
		program.changeOutside("a", false);
		program.changeOutside("a", true);
	}
	SECTION("since it was left muted")
	{
		program.mute.start(program.sources.walk(onProgram));
		REQUIRE(program.mute.leaveMuted("a", true));
		program.mute.restore(program.sources.walk(onProgram));
		// Opened and muted again, with only the last told.
		program.mute.changedOutside("a", true);
		program.mute.resume(program.sources.walk(onProgram));
		REQUIRE(program.mute.leaveMuted("a", false));
	}
	REQUIRE(program.mute.leaveMuted("a", true));
	program.mute.restore(program.sources.walk(onProgram));
	program.mute.resume(program.sources.walk(onProgram));
	CHECK_FALSE(program.mute.holds("a"));
	CHECK(program.mute.leavesMuted("copy"));
	REQUIRE(program.mute.leaveMuted("a", false));
	program.mute.restore(program.sources.walk(onProgram));
	CHECK(program.sources.isMuted("a"));
	CHECK_FALSE(program.sources.isMuted("copy"));
}

struct Ending {
	bool sourceMuted = false;
	bool copyMuted = false;
	bool sourceMutedAfterCrash = false;
};

// What happens to a source and to its copy while a replay is on air, one letter each: M marks the
// source to be left muted and T takes that back, O and U are the user opening and muting it, o and
// u the same with its copy, and from - to + the replay is not heard. Empty for an order that
// cannot be: OBS signals no mute that is as it was, and nothing is marked off air.
std::optional<Ending> endingOf(const std::string &order)
{
	Program program;
	WalkedSource copy = privateInput("copy", "name of a");
	copy.copyOf = "a";
	program.sources.add(copy);
	const std::vector<std::string> onProgram{"a", "copy"};
	program.mute.start(program.sources.walk(onProgram));
	bool heard = true;
	for (const char act : order) {
		if (act == '-') {
			program.mute.restore(program.sources.walk(onProgram));
			heard = false;
		} else if (act == '+') {
			program.mute.resume(program.sources.walk(onProgram));
			heard = true;
		} else if (act == 'M' || act == 'T') {
			if (!heard) {
				return std::nullopt;
			}
			program.mute.leaveMuted("a", act == 'M');
		} else {
			const std::string changed = act == 'O' || act == 'U' ? "a" : "copy";
			const bool muted = act == 'U' || act == 'u';
			if (program.sources.isMuted(changed) == muted) {
				return std::nullopt;
			}
			program.changeOutside(changed, muted);
		}
	}

	FakeSources loaded;
	loaded.add(program.sources.walk({"a"}).front());
	ProgramMute afterCrash(loaded);
	afterCrash.load(program.mute.journal(), loaded.all());

	program.mute.restore(program.sources.walk(onProgram));
	return Ending{.sourceMuted = program.sources.isMuted("a"),
		      .copyMuted = program.sources.isMuted("copy"),
		      .sourceMutedAfterCrash = loaded.isMuted("a")};
}

// Every order of up to that many of the letters.
std::vector<std::string> ordersOf(const std::string &letters, size_t longest)
{
	std::vector<std::string> orders{""};
	for (size_t from = 0, length = 0; length < longest; ++length) {
		const size_t to = orders.size();
		for (; from < to; ++from) {
			for (const char letter : letters) {
				orders.push_back(orders[from] + letter);
			}
		}
	}
	return orders;
}

TEST_CASE("a replay that is not heard for a while ends as one that always is")
{
	size_t compared = 0;
	for (const std::string &order : ordersOf("MTOUou", 4)) {
		const std::optional<Ending> expected = endingOf(order);
		if (!expected) {
			continue;
		}
		for (size_t off = 0; off <= order.size(); ++off) {
			for (size_t on = off; on <= order.size(); ++on) {
				const std::string silent = order.substr(off, on - off);
				const std::string rest = order.substr(on);
				// What they open in between is muted again with the program, so marks and
				// mutes around it do not mean what they do in a replay that is always
				// heard.
				const size_t opened = order.find_first_of("Oo", off);
				if (opened < on && order.find_first_of("MU", opened) != std::string::npos) {
					continue;
				}
				const std::string interrupted = order.substr(0, off) + "-" + silent + "+" + rest;
				const std::optional<Ending> ending = endingOf(interrupted);
				if (!ending) {
					continue;
				}
				CAPTURE(interrupted);
				CHECK(ending->sourceMuted == expected->sourceMuted);
				CHECK(ending->copyMuted == expected->copyMuted);
				++compared;
			}
		}
	}
	CHECK(compared > 1000);
}

TEST_CASE("a crash leaves a source as the end of the replay would")
{
	size_t compared = 0;
	for (const std::string &order : ordersOf("MTOUou", 3)) {
		for (size_t off = 0; off <= order.size(); ++off) {
			for (size_t on = off; on <= order.size() + 1; ++on) {
				std::string interrupted = order;
				if (on <= order.size()) {
					interrupted.insert(on, "+");
				}
				interrupted.insert(off, "-");
				const std::optional<Ending> ending = endingOf(interrupted);
				if (!ending) {
					continue;
				}
				CAPTURE(interrupted);
				CHECK(ending->sourceMutedAfterCrash == ending->sourceMuted);
				++compared;
			}
		}
	}
	CHECK(compared > 500);
}

TEST_CASE("a copy made the first time a replay was heard is given back after the second")
{
	Program program;
	program.mute.start(program.sources.walk({"a"}));
	program.sources.add(mutedCopy("copy", "name of a"));
	program.mute.restore({});
	program.mute.resume(program.sources.walk({"copy"}));
	CHECK(program.mute.holds("copy"));
	program.mute.restore({});
	CHECK_FALSE(program.sources.isMuted("copy"));
}

TEST_CASE("a private source is muted and given back but not journaled")
{
	Program program;
	program.sources.add(privateInput("copy", "window"));
	program.mute.start(program.sources.walk({"a", "copy"}));
	CHECK(program.mute.journal() == Journal{entryOf("a")});
	program.mute.restore({});
	CHECK(program.sources.calls == Calls{"+a", "+copy", "-a", "-copy"});
}

TEST_CASE("a private copy that inherited the mute is given back")
{
	Program program;
	WalkedSource copy = privateInput("copy", "name of a");
	copy.muted = true;
	program.sources.add(copy);
	program.mute.start(program.sources.walk({"a"}));
	program.sources.takeCalls();

	SECTION("with the rest")
	{
		program.mute.walkAgain(program.sources.walk({"copy"}));
		CHECK(program.sources.calls.empty());
		CHECK(program.mute.journal() == Journal{entryOf("a")});
		program.mute.restore({});
		CHECK_FALSE(program.sources.isMuted("copy"));
	}
	SECTION("unless it was changed since")
	{
		program.mute.walkAgain(program.sources.walk({"copy"}));
		program.changeOutside("copy", true);
		program.mute.walkAgain(program.sources.walk({"copy"}));
		program.mute.restore({});
		CHECK(program.sources.isMuted("copy"));
	}
	CHECK_FALSE(program.sources.isMuted("a"));
}

TEST_CASE("a private copy of a source renamed since its mute is given back")
{
	Program program;
	WalkedSource copy = privateInput("copy", "name of a");
	copy.muted = true;
	program.mute.start(program.sources.walk({"a"}));
	program.sources.takeCalls();
	program.sources.rename("a", "new name");

	SECTION("with the new name")
	{
		copy.name = "new name";
	}
	SECTION("with the old one, from before it was renamed") {}
	program.sources.add(copy);
	program.mute.walkAgain(program.sources.walk({"copy", "a"}));
	CHECK(program.sources.calls.empty());
	CHECK(program.mute.journal() == Journal{{"a", "new name"}});
	program.mute.restore({});
	CHECK(program.sources.calls == Calls{"-a", "-copy"});
}

TEST_CASE("a source is held until it is given back or someone else changes its mute")
{
	Program program;
	CHECK_FALSE(program.mute.holds("a"));
	program.mute.start(program.sources.walk({"a", "b"}));
	CHECK(program.mute.holds("a"));
	CHECK_FALSE(program.mute.holds("c"));
	program.changeOutside("a", true);
	CHECK_FALSE(program.mute.holds("a"));
	CHECK(program.mute.holds("b"));
	program.mute.restore({});
	CHECK_FALSE(program.mute.holds("b"));
}

TEST_CASE("the journal has the names of when it is asked for")
{
	Program program;
	program.mute.start(program.sources.walk({"a", "b"}));
	program.sources.rename("a", "new name");
	CHECK(program.mute.journal() == Journal{{"a", "new name"}, entryOf("b")});
	program.sources.remove("a");
	CHECK(program.mute.journal() == Journal{{"a", ""}, entryOf("b")});
}

TEST_CASE("a crash during the replay does not open a source the user muted")
{
	Program program;
	program.sources.rename("a", "Mic");
	program.sources.rename("c", "Off the program");
	program.sources.set("c", true);
	program.mute.start(program.sources.walk({"a", "b"}));

	LoadedCollection after;
	SECTION("that took the name of one removed")
	{
		program.sources.remove("a");
		program.sources.rename("c", "Mic");
		for (const WalkedSource &source : program.sources.all()) {
			after.sources.add(source);
		}
		after.load(program.mute.journal());
		CHECK(after.sources.calls == Calls{"-b"});
	}
	SECTION("that took the name of one renamed, in a duplicate of the collection")
	{
		program.sources.rename("a", "Mic old");
		program.sources.rename("c", "Mic");
		for (WalkedSource source : program.sources.all()) {
			source.uuid += "2";
			after.sources.add(source);
		}
		after.load(program.mute.journal());
		CHECK(after.sources.calls == Calls{"-a2", "-b2"});
	}
}

TEST_CASE("a copy that no walk met during the airing is given back at its end")
{
	Program program;
	program.mute.start(program.sources.walk({"a", "b"}));
	program.sources.add(mutedCopy("copy", "name of a"));
	program.sources.takeCalls();

	SECTION("met by the last walk")
	{
		program.mute.restore(program.sources.walk({"b", "copy"}));
		CHECK(program.sources.calls == Calls{"-a", "-b", "-copy"});
	}
	SECTION("met by a walk that comes late")
	{
		program.mute.restore({});
		program.mute.walkAgain(program.sources.walk({"copy"}));
		CHECK(program.sources.calls == Calls{"-a", "-b", "-copy"});
	}
	SECTION("met by the last walk of a second restore")
	{
		program.mute.restore({});
		program.mute.restore(program.sources.walk({"copy"}));
		CHECK(program.sources.calls == Calls{"-a", "-b", "-copy"});
	}
	CHECK(program.mute.journal().empty());
}

TEST_CASE("a copy of a source that the user opened is given back")
{
	Program program;
	program.mute.start(program.sources.walk({"a", "b"}));
	program.sources.add(mutedCopy("copy", "name of a"));
	program.changeOutside("a", false);
	SECTION("met during the airing")
	{
		program.mute.walkAgain(program.sources.walk({"b", "copy"}));
		program.mute.restore({});
	}
	SECTION("met by the last walk")
	{
		program.mute.restore(program.sources.walk({"b", "copy"}));
	}
	CHECK_FALSE(program.sources.isMuted("copy"));
	CHECK_FALSE(program.sources.isMuted("b"));
}

TEST_CASE("a copy the user mutes after the replay stays theirs")
{
	Program program;
	program.mute.start(program.sources.walk({"a"}));
	program.mute.restore({});
	program.sources.add(privateInput("copy", "name of a"));
	program.changeOutside("copy", true);
	program.mute.walkAgain(program.sources.walk({"copy"}));
	program.mute.restore(program.sources.walk({"copy"}));
	CHECK(program.sources.isMuted("copy"));
}

TEST_CASE("what an airing muted says nothing of the copies in the next one")
{
	Program program;
	program.mute.start(program.sources.walk({"a"}));
	program.mute.restore({});
	program.sources.add(mutedCopy("copy", "name of a"));
	program.mute.start(program.sources.walk({"b"}));
	program.mute.walkAgain(program.sources.walk({"copy"}));
	program.mute.restore({});
	CHECK(program.sources.isMuted("copy"));
}

TEST_CASE("a copy the user mutes before a replay that cuts a give back stays theirs")
{
	Program program;
	program.sources.add(privateInput("copy", "name of b"));
	program.mute.start(program.sources.walk({"a", "b"}));
	program.sources.onSignal = [&](const std::string &uuid, bool) {
		if (uuid == "a") {
			program.sources.onSignal = nullptr;
			program.changeOutside("copy", true);
			program.mute.start(program.sources.walk({"b", "copy"}));
		}
	};
	program.mute.restore({});
	program.mute.restore({});
	CHECK(program.sources.isMuted("copy"));
	CHECK_FALSE(program.sources.isMuted("b"));
}

TEST_CASE("an inherited copy met while the program is given back is given back too")
{
	Program program;
	WalkedSource copy = privateInput("copy", "name of b");
	copy.muted = true;
	program.sources.add(copy);
	program.mute.start(program.sources.walk({"a", "b"}));
	program.sources.onSignal = [&](const std::string &uuid, bool) {
		if (uuid == "a") {
			program.mute.walkAgain(program.sources.walk({"c", "copy"}));
		}
	};
	program.mute.restore({});
	CHECK(program.sources.calls == Calls{"+a", "+b", "-a", "-b", "-copy"});
}

TEST_CASE("a copy the user mutes while the program is given back stays theirs")
{
	Program program;
	program.sources.add(privateInput("copy", "name of b"));
	program.mute.start(program.sources.walk({"a", "b"}));
	program.sources.onSignal = [&](const std::string &uuid, bool) {
		if (uuid == "a") {
			program.changeOutside("copy", true);
			program.mute.walkAgain(program.sources.walk({"copy"}));
		}
	};
	program.mute.restore({});
	CHECK(program.sources.calls == Calls{"+a", "+b", "-a", "-b"});
	CHECK(program.sources.isMuted("copy"));
}

TEST_CASE("a muted source that inherited nothing stays the user's")
{
	Program program;
	std::vector<std::string> first{"a"};
	WalkedSource other = privateInput("other", "name of a");
	bool bMuted = false;

	SECTION("a private one met in the first walk")
	{
		first = {"a", "other"};
	}
	SECTION("a private one with another name")
	{
		other.name = "name of b";
	}
	SECTION("a public one with the same name")
	{
		other.isPrivate = false;
	}
	SECTION("a private one with the name of a private one")
	{
		program.sources.add(privateInput("copy", "window"));
		first = {"a", "copy"};
		other.name = "window";
	}
	SECTION("a private one with the name of one the user muted")
	{
		first = {"a", "b"};
		other.name = "name of b";
		bMuted = true;
	}
	SECTION("a private one without a name")
	{
		WalkedSource nameless = audibleInput("nameless");
		nameless.name.clear();
		program.sources.add(nameless);
		first = {"a", "nameless"};
		other.name.clear();
	}

	other.muted = true;
	program.sources.add(other);
	program.mute.start(program.sources.walk(first));
	program.changeOutside("b", false);
	program.changeOutside("b", bMuted);
	program.mute.walkAgain(program.sources.walk({"a", "other"}));
	program.mute.restore({});
	CHECK(program.sources.isMuted("other"));
	CHECK_FALSE(program.sources.isMuted("a"));
}

TEST_CASE("a copy that can be of a source the user muted is left as it is")
{
	const bool metOnAir = GENERATE(true, false);
	CAPTURE(metOnAir);
	Program program;
	program.sources.rename("b", "mic");
	std::vector<std::string> first{"a", "b"};
	std::vector<std::string> later{"b", "copy"};
	// Without copyOf it can as well be one of b, from before that was renamed.
	WalkedSource copy = mutedCopy("copy", "mic");
	bool mutedOnAir = false;

	SECTION("muted before the replay") {}
	SECTION("muted during it")
	{
		first = {"b"};
		mutedOnAir = true;
	}
	SECTION("met after its copy")
	{
		first = {"b"};
		later = {"copy", "a"};
	}
	SECTION("that no walk meets")
	{
		first = {"b"};
		copy.copyOf = "a";
	}
	SECTION("that is gone")
	{
		first = {"b"};
		copy.copyOf = "gone";
	}
	SECTION("of another type")
	{
		first = {"b"};
		copy.kind = "game_capture";
	}

	program.sources.set("a", !mutedOnAir);
	program.mute.start(program.sources.walk(first));
	program.sources.rename("b", "mic old");
	program.sources.rename("a", "mic");
	if (mutedOnAir) {
		program.changeOutside("a", true);
	}
	program.sources.add(copy);
	if (metOnAir) {
		program.mute.walkAgain(program.sources.walk(later));
		CHECK_FALSE(program.mute.holds("copy"));
	}
	program.mute.restore(program.sources.walk(later));
	CHECK(program.sources.calls == Calls{"+b", "-b"});
}

TEST_CASE("a copy of a source the user muted and renamed is left as it is")
{
	Program program;
	program.sources.rename("b", "mic");
	program.sources.set("a", true);
	program.mute.start(program.sources.walk({"a", "b"}));
	WalkedSource copy = mutedCopy("copy", "mic");
	copy.copyOf = "a";
	program.sources.add(copy);
	program.mute.walkAgain(program.sources.walk({"copy"}));
	program.mute.restore({});
	CHECK(program.sources.calls == Calls{"+b", "-b"});
}

TEST_CASE("a copy whose name says too little to make it the user's is given back")
{
	Program program;
	program.sources.rename("b", "mic");
	program.sources.set("a", true);
	WalkedSource copy = mutedCopy("copy", "mic");
	program.mute.start(program.sources.walk({"a", "b"}));
	program.sources.rename("b", "mic old");
	program.sources.takeCalls();

	SECTION("when it is known to be of a source muted here")
	{
		program.sources.rename("a", "mic");
		copy.copyOf = "b";
	}
	SECTION("when they opened the source that has it now")
	{
		program.sources.rename("a", "mic");
		program.changeOutside("a", false);
	}
	SECTION("when they opened the source it is of")
	{
		program.changeOutside("a", false);
		copy.copyOf = "a";
	}
	SECTION("when their source is of another type")
	{
		WalkedSource capture = mutedInput("capture", "mic");
		capture.kind = "game_capture";
		program.sources.add(capture);
		program.mute.walkAgain(program.sources.walk({"capture"}));
	}
	SECTION("when their source is private")
	{
		program.sources.add(mutedCopy("other", "mic"));
		program.mute.changedOutside("other", true);
	}
	SECTION("when a source muted here has it too")
	{
		program.sources.rename("a", "mic");
		program.sources.rename("b", "mic");
	}
	program.sources.add(copy);
	program.mute.walkAgain(program.sources.walk({"b", "copy"}));
	CHECK(program.mute.holds("copy"));
	program.mute.restore({});
	CHECK(program.sources.calls == Calls{"-b", "-copy"});
}

TEST_CASE("a restore says whether the file still has mutes to take out")
{
	Program program;

	SECTION("not when nothing was saved meanwhile")
	{
		program.mute.saved();
		program.mute.start(program.sources.walk({"a"}));
		CHECK_FALSE(program.mute.restore({}));
	}
	SECTION("until a save after a save on air")
	{
		program.mute.start(program.sources.walk({"a"}));
		program.mute.saved();
		CHECK(program.mute.restore({}));
		CHECK(program.mute.restore({}));
		program.mute.saved();
		CHECK_FALSE(program.mute.restore({}));
	}
	SECTION("also when the source was handed back after the save")
	{
		program.mute.start(program.sources.walk({"a"}));
		program.mute.saved();
		program.changeOutside("a", false);
		CHECK(program.mute.restore({}));
	}
	SECTION("not when a later save found everything handed back")
	{
		program.mute.start(program.sources.walk({"a"}));
		program.mute.saved();
		program.changeOutside("a", false);
		program.mute.saved();
		CHECK_FALSE(program.mute.restore({}));
	}
	SECTION("also after another airing that was not saved")
	{
		program.mute.start(program.sources.walk({"a"}));
		program.mute.saved();
		program.mute.restore({});
		program.mute.start(program.sources.walk({"b"}));
		CHECK(program.mute.restore({}));
	}
	SECTION("not when only private sources were muted")
	{
		program.sources.add(privateInput("copy", "window"));
		program.mute.start(program.sources.walk({"copy"}));
		program.mute.saved();
		CHECK_FALSE(program.mute.restore({}));
	}
}

TEST_CASE("a mute changed from inside another one stays as it was set")
{
	Program program;

	SECTION("of the source being muted")
	{
		program.sources.onSignal = [&](const std::string &uuid, bool muted) {
			if (uuid == "a" && muted) {
				program.changeOutside("a", false);
			}
		};
		program.mute.start(program.sources.walk({"a", "b"}));
		CHECK(program.mute.journal() == Journal{entryOf("b")});
		program.mute.restore({});
		CHECK(program.sources.calls == Calls{"+a", "+b", "-b"});
	}
	SECTION("of a source muted before")
	{
		program.sources.onSignal = [&](const std::string &uuid, bool muted) {
			if (uuid == "b" && muted) {
				program.changeOutside("a", false);
			}
		};
		program.mute.start(program.sources.walk({"a", "b", "c"}));
		CHECK(program.mute.journal() == Journal{entryOf("b"), entryOf("c")});
		program.mute.restore({});
		CHECK(program.sources.calls == Calls{"+a", "+b", "+c", "-b", "-c"});
	}
	SECTION("of a source still to be muted")
	{
		program.sources.onSignal = [&](const std::string &uuid, bool muted) {
			if (uuid == "a" && muted) {
				program.changeOutside("b", false);
				program.changeOutside("c", true);
			}
		};
		program.mute.start(program.sources.walk({"a", "b", "c"}));
		program.mute.restore({});
		CHECK(program.sources.calls == Calls{"+a", "-a"});
		CHECK(program.sources.isMuted("c"));
	}
	SECTION("of the source being given back")
	{
		program.sources.onSignal = [&](const std::string &uuid, bool muted) {
			if (uuid == "a" && !muted) {
				program.changeOutside("a", true);
			}
		};
		program.mute.start(program.sources.walk({"a", "b"}));
		program.mute.restore({});
		program.mute.restore({});
		CHECK(program.sources.calls == Calls{"+a", "+b", "-a", "-b"});
		CHECK(program.sources.isMuted("a"));
	}
	SECTION("of the source to be given back next")
	{
		program.sources.onSignal = [&](const std::string &uuid, bool muted) {
			if (uuid == "a" && !muted) {
				program.changeOutside("b", true);
			}
		};
		program.mute.start(program.sources.walk({"a", "b", "c"}));
		program.mute.restore({});
		CHECK(program.sources.calls == Calls{"+a", "+b", "+c", "-a", "-c"});
		CHECK(program.sources.isMuted("b"));
	}
	CHECK(program.mute.journal().empty());
}

TEST_CASE("a replay that ends while the program is being muted leaves nothing muted")
{
	Program program;
	program.sources.onSignal = [&](const std::string &uuid, bool muted) {
		if (uuid == "b" && muted) {
			program.mute.restore({});
		}
	};
	program.mute.start(program.sources.walk({"a", "b", "c"}));
	CHECK(program.sources.calls == Calls{"+a", "+b", "-a", "-b"});
	CHECK(program.mute.journal().empty());
}

TEST_CASE("a walk from inside a mute mutes each source once")
{
	Program program;
	program.sources.onSignal = [&](const std::string &uuid, bool muted) {
		if (uuid == "a" && muted) {
			program.mute.walkAgain(program.sources.walk({"a", "b", "d"}));
		}
	};
	program.mute.start(program.sources.walk({"a", "b", "c"}));
	CHECK(program.sources.takeCalls() == Calls{"+a", "+b", "+d", "+c"});
	program.mute.restore({});
	CHECK(program.sources.calls == Calls{"-a", "-b", "-c", "-d"});
}

TEST_CASE("a replay that starts while the program is given back finds it muted")
{
	Program program;
	program.mute.start(program.sources.walk({"a", "b"}));
	program.sources.takeCalls();
	program.sources.onSignal = [&](const std::string &uuid, bool muted) {
		if (uuid == "a" && !muted) {
			program.sources.onSignal = nullptr;
			program.mute.start(program.sources.walk({"a", "b"}));
		}
	};
	program.mute.restore({});
	CHECK(program.sources.takeCalls() == Calls{"-a", "+a"});
	CHECK(program.mute.journal() == Journal{entryOf("a"), entryOf("b")});
	program.mute.restore({});
	CHECK(program.sources.calls == Calls{"-a", "-b"});
}

TEST_CASE("a source marked to be left muted is not given back")
{
	Program program;
	program.mute.start(program.sources.walk({"a", "b"}));
	program.sources.takeCalls();
	CHECK_FALSE(program.mute.leavesMuted("a"));
	CHECK(program.mute.leaveMuted("a", true));
	CHECK(program.mute.leavesMuted("a"));
	CHECK_FALSE(program.mute.leavesMuted("b"));
	CHECK(program.mute.holds("a"));

	SECTION("when the replay ends")
	{
		program.mute.restore({});
	}
	SECTION("when the program is still there at the end")
	{
		program.mute.restore(program.sources.walk({"a", "b"}));
	}
	SECTION("whatever comes after it")
	{
		program.mute.walkAgain(program.sources.walk({"a", "b"}));
		program.mute.start(program.sources.walk({"a", "b"}));
		program.mute.restore({});
		program.mute.restore(program.sources.walk({"a", "b"}));
		program.mute.walkAgain(program.sources.walk({"a", "b"}));
	}
	CHECK(program.sources.takeCalls() == Calls{"-b"});
	CHECK_FALSE(program.mute.holds("a"));
	CHECK_FALSE(program.mute.leavesMuted("a"));

	// To the next replay it is one that the user muted.
	program.mute.start(program.sources.walk({"a", "b"}));
	CHECK_FALSE(program.mute.holds("a"));
	program.mute.restore({});
	CHECK(program.sources.calls == Calls{"+b", "-b"});
}

TEST_CASE("a mark taken back leaves the source as it was")
{
	Program program;
	program.mute.start(program.sources.walk({"a", "b"}));
	CHECK(program.mute.leaveMuted("a", true));
	CHECK(program.mute.leaveMuted("a", false));
	CHECK_FALSE(program.mute.leavesMuted("a"));
	CHECK(program.mute.journal() == Journal{entryOf("a"), entryOf("b")});
	program.sources.takeCalls();
	program.mute.restore({});
	CHECK(program.sources.calls == Calls{"-a", "-b"});
}

TEST_CASE("a mark says whether it changed anything")
{
	Program program;
	CHECK_FALSE(program.mute.leaveMuted("a", true));
	program.mute.start(program.sources.walk({"a", "b"}));
	program.changeOutside("b", false);

	CHECK_FALSE(program.mute.leaveMuted("a", false));
	CHECK(program.mute.leaveMuted("a", true));
	CHECK_FALSE(program.mute.leaveMuted("a", true));
	CHECK(program.mute.leaveMuted("a", false));
	CHECK_FALSE(program.mute.leaveMuted("a", false));
	// The user's, one that was never on the program and one that does not exist.
	for (const char *uuid : {"b", "c", "nobody", ""}) {
		CAPTURE(uuid);
		CHECK_FALSE(program.mute.leaveMuted(uuid, true));
		CHECK_FALSE(program.mute.leaveMuted(uuid, false));
	}
	program.sources.takeCalls();
	program.mute.restore({});
	CHECK(program.sources.calls == Calls{"-a"});
}

TEST_CASE("a mark that comes when the replay is over does nothing")
{
	Program program;
	program.mute.start(program.sources.walk({"a", "b"}));
	CHECK(program.mute.leaveMuted("a", true));
	program.mute.restore({});
	program.sources.takeCalls();

	CHECK_FALSE(program.mute.leaveMuted("b", true));
	CHECK_FALSE(program.mute.leaveMuted("a", false));
	CHECK(program.sources.calls.empty());
	CHECK(program.sources.isMuted("a"));
	CHECK_FALSE(program.sources.isMuted("b"));

	program.mute.start(program.sources.walk({"b"}));
	CHECK_FALSE(program.mute.leavesMuted("b"));
	program.mute.restore({});
	CHECK_FALSE(program.sources.isMuted("b"));
}

TEST_CASE("the journal does not name what is to be left muted")
{
	Program program;
	program.mute.start(program.sources.walk({"a", "b"}));
	program.mute.saved();
	CHECK(program.mute.leaveMuted("a", true));
	CHECK(program.mute.journal() == Journal{entryOf("b")});

	SECTION("which a crash leaves muted")
	{
		LoadedCollection next;
		next.sources.add(program.sources.walk({"a"}).front());
		next.sources.add(program.sources.walk({"b"}).front());
		next.load(program.mute.journal());
		CHECK(next.sources.calls == Calls{"-b"});
	}
	SECTION("nor needs a save at the end once it is in the file")
	{
		CHECK(program.mute.leaveMuted("b", true));
		CHECK(program.mute.journal().empty());
		program.mute.saved();
		CHECK_FALSE(program.mute.restore({}));
	}
	SECTION("but needs one while the file still names it")
	{
		CHECK(program.mute.leaveMuted("b", true));
		CHECK(program.mute.restore({}));
		CHECK(program.mute.journal().empty());
	}
}

TEST_CASE("a mark covers the copies of the source")
{
	Program program;
	program.mute.start(program.sources.walk({"a", "b"}));
	program.sources.add(mutedCopy("copy", "name of a"));

	SECTION("that were on the program")
	{
		program.mute.walkAgain(program.sources.walk({"copy"}));
		CHECK(program.mute.originalOf("copy") == "a");
		CHECK(program.mute.leaveMuted("a", true));
		CHECK(program.mute.leavesMuted("copy"));
		program.mute.restore({});
	}
	SECTION("that come later in the replay")
	{
		CHECK(program.mute.leaveMuted("a", true));
		program.mute.walkAgain(program.sources.walk({"copy"}));
		CHECK(program.mute.leavesMuted("copy"));
		program.mute.restore({});
	}
	SECTION("that come later in the replay and sound, from before it")
	{
		CHECK(program.mute.leaveMuted("a", true));
		program.sources.set("copy", false);
		program.mute.walkAgain(program.sources.walk({"copy"}));
		CHECK(program.mute.leavesMuted("copy"));
		program.mute.restore({});
	}
	SECTION("that are first met as the replay ends")
	{
		CHECK(program.mute.leaveMuted("a", true));
		program.mute.restore(program.sources.walk({"copy"}));
	}
	SECTION("that are first met when it is over")
	{
		CHECK(program.mute.leaveMuted("a", true));
		program.mute.restore({});
		program.mute.walkAgain(program.sources.walk({"copy"}));
	}
	SECTION("that are made once it is gone")
	{
		CHECK(program.mute.leaveMuted("a", true));
		program.sources.remove("a");
		program.mute.walkAgain(program.sources.walk({"copy"}));
		CHECK(program.mute.leavesMuted("copy"));
		program.mute.restore({});
		program.sources.add(mutedInput("a", "name of a"));
	}
	CHECK(program.sources.isMuted("a"));
	CHECK(program.sources.isMuted("copy"));
	CHECK_FALSE(program.sources.isMuted("b"));
	CHECK_FALSE(program.mute.holds("copy"));
}

TEST_CASE("a mark covers a copy whatever name the source had")
{
	Program program;
	program.mute.start(program.sources.walk({"a"}));
	program.mute.leaveMuted("a", true);
	program.sources.rename("a", "new name");
	SECTION("the one it had")
	{
		program.sources.add(mutedCopy("copy", "name of a"));
	}
	SECTION("the one it has")
	{
		program.sources.add(privateInput("copy", "new name"));
	}
	SECTION("the one it had, that another source took")
	{
		WalkedSource copy = mutedCopy("copy", "name of a");
		copy.copyOf = "b";
		program.sources.add(copy);
		program.sources.rename("b", "name of a");
		program.mute.walkAgain(program.sources.walk({"b"}));
	}
	program.mute.walkAgain(program.sources.walk({"copy"}));
	CHECK(program.mute.originalOf("copy") == "a");
	program.mute.restore({});
	CHECK(program.sources.isMuted("a"));
	CHECK(program.sources.isMuted("copy"));
	CHECK_FALSE(program.sources.isMuted("b"));
}

TEST_CASE("a mark on the copies of a source mutes the source")
{
	Program program;
	WalkedSource copy = privateInput("copy", "name of a");
	copy.copyOf = "a";
	program.sources.add(copy);

	SECTION("which the next copy is made from")
	{
		program.mute.start(program.sources.walk({"copy", "b"}));
		program.mute.saved();
		program.sources.takeCalls();
		CHECK(program.mute.originalOf("copy") == "a");
		CHECK(program.mute.leaveMuted("a", true));
		CHECK(program.sources.takeCalls() == Calls{"+a"});
		CHECK(program.mute.leavesMuted("a"));
		CHECK(program.mute.journal() == Journal{entryOf("b")});

		SECTION("and leaves both muted")
		{
			program.mute.restore({});
			CHECK(program.sources.calls == Calls{"-b"});
		}
		SECTION("and gives both back when it is taken back")
		{
			CHECK(program.mute.leaveMuted("a", false));
			CHECK(program.mute.journal() == Journal{entryOf("a"), entryOf("b")});
			program.mute.restore({});
			CHECK(program.sources.calls == Calls{"-a", "-b", "-copy"});
		}
		SECTION("and leaves both muted when the replay ends from inside that mute")
		{
			CHECK(program.mute.leaveMuted("a", false));
			program.mute.restore({});
			program.mute.start(program.sources.walk({"copy"}));
			program.sources.takeCalls();
			program.sources.onSignal = [&](const std::string &, bool) {
				program.sources.onSignal = nullptr;
				program.mute.restore({});
			};
			CHECK(program.mute.leaveMuted("a", true));
			CHECK(program.sources.calls == Calls{"+a"});
		}
	}
	SECTION("unless the user had muted it, which it stays")
	{
		program.sources.set("a", true);
		program.mute.start(program.sources.walk({"copy"}));
		CHECK(program.mute.leaveMuted("a", true));
		CHECK_FALSE(program.mute.holds("a"));
		CHECK(program.mute.leaveMuted("a", false));
		program.mute.restore({});
		CHECK(program.sources.calls == Calls{"+copy", "-copy"});
		CHECK(program.sources.isMuted("a"));
	}
	SECTION("also when the user opened it during the replay")
	{
		SECTION("once it was muted here")
		{
			program.mute.start(program.sources.walk({"copy", "a"}));
		}
		SECTION("once they had muted it before")
		{
			program.sources.set("a", true);
			program.mute.start(program.sources.walk({"copy", "a"}));
		}
		SECTION("off the program")
		{
			program.sources.set("a", true);
			program.mute.start(program.sources.walk({"copy"}));
		}
		program.changeOutside("a", false);
		program.sources.takeCalls();
		CHECK(program.mute.leaveMuted("a", true));
		program.mute.walkAgain(program.sources.walk({"copy", "a"}));
		program.mute.restore(program.sources.walk({"copy", "a"}));
		CHECK(program.sources.calls == Calls{"+a"});
		CHECK(program.sources.isMuted("a"));
		CHECK(program.sources.isMuted("copy"));
	}
	SECTION("unless it is gone")
	{
		program.mute.start(program.sources.walk({"copy"}));
		program.sources.remove("a");
		CHECK(program.mute.leaveMuted("a", true));
		CHECK_FALSE(program.mute.holds("a"));
		program.mute.restore({});
		CHECK(program.sources.calls == Calls{"+copy"});
	}
	SECTION("when it is back on the program, if it was gone")
	{
		program.mute.start(program.sources.walk({"copy", "a"}));
		program.changeOutside("a", false);
		program.sources.remove("a");
		CHECK(program.mute.leaveMuted("a", true));
		program.sources.add(audibleInput("a"));
		program.mute.walkAgain(program.sources.walk({"copy", "a"}));
		CHECK(program.mute.leavesMuted("a"));
		program.mute.restore({});
		CHECK(program.sources.isMuted("a"));
		CHECK(program.sources.isMuted("copy"));
	}
}

TEST_CASE("sources that show the same name are marked apart")
{
	Program program;
	program.sources.add(privateInput("window", "name of a"));
	WalkedSource capture = privateInput("capture", "name of a");
	capture.kind = "game_capture";
	program.sources.add(capture);
	program.mute.start(program.sources.walk({"a", "window", "capture"}));

	// A private one of the same type can be a copy, and one of another type cannot.
	CHECK(program.mute.originalOf("window") == "a");
	CHECK(program.mute.originalOf("capture") == "capture");
	std::string left = "a";
	std::string given = "capture";
	SECTION("the public one") {}
	SECTION("the other one")
	{
		std::swap(left, given);
	}
	CHECK(program.mute.leaveMuted(left, true));
	CHECK(program.mute.leavesMuted(left));
	CHECK_FALSE(program.mute.leavesMuted(given));
	CHECK(program.mute.leavesMuted("window") == (left == "a"));
	program.mute.restore({});
	CHECK(program.sources.isMuted(left));
	CHECK_FALSE(program.sources.isMuted(given));
}

TEST_CASE("copies of a source that is gone are marked together")
{
	Program program;
	for (const char *uuid : {"copy 1", "copy 2", "copy 3"}) {
		program.sources.add(privateInput(uuid, "gone"));
	}
	program.mute.start(program.sources.walk({"copy 2", "copy 1"}));
	CHECK(program.mute.originalOf("copy 2") == "copy 2");
	CHECK(program.mute.originalOf("copy 1") == "copy 2");
	program.sources.takeCalls();
	CHECK(program.mute.leaveMuted("copy 2", true));
	CHECK(program.sources.calls.empty());
	program.mute.walkAgain(program.sources.walk({"copy 3"}));
	program.mute.restore({});
	CHECK(program.sources.calls == Calls{"+copy 3"});
}

TEST_CASE("a mark on the copies of a source that is gone mutes none of them")
{
	Program program;
	program.sources.add(privateInput("copy 1", "gone"));
	program.sources.add(privateInput("copy 2", "gone"));
	program.mute.start(program.sources.walk({"copy 1", "copy 2"}));
	program.sources.takeCalls();
	// The next replay has the second one alone, with the first already given back.
	program.sources.onSignal = [&](const std::string &, bool) {
		program.sources.onSignal = nullptr;
		program.mute.start(program.sources.walk({"copy 2"}));
	};
	program.mute.restore({});
	CHECK(program.mute.leaveMuted("copy 1", true));
	program.mute.restore({});
	CHECK(program.sources.calls == Calls{"-copy 1"});
	CHECK(program.sources.isMuted("copy 2"));
}

TEST_CASE("a source the user opens is theirs whatever its mark")
{
	Program program;
	program.mute.start(program.sources.walk({"a", "b"}));
	program.sources.takeCalls();
	program.sources.add(mutedCopy("copy", "name of a"));

	SECTION("before the mark")
	{
		program.changeOutside("a", false);
		CHECK_FALSE(program.mute.leaveMuted("a", true));
	}
	SECTION("after it")
	{
		CHECK(program.mute.leaveMuted("a", true));
		program.changeOutside("a", false);
	}
	SECTION("after it, as a walk finds first")
	{
		CHECK(program.mute.leaveMuted("a", true));
		program.sources.set("a", false);
		program.mute.walkAgain(program.sources.walk({"a"}));
	}
	CHECK_FALSE(program.mute.holds("a"));
	CHECK(program.sources.calls.empty());
	CHECK(program.mute.journal() == Journal{entryOf("b")});

	// With the mark gone, a copy from before they opened it is opened too.
	program.mute.walkAgain(program.sources.walk({"copy"}));
	CHECK(program.mute.holds("copy"));
	CHECK_FALSE(program.mute.leavesMuted("copy"));
	program.mute.restore({});
	CHECK_FALSE(program.sources.isMuted("a"));
	CHECK_FALSE(program.sources.isMuted("copy"));
}

TEST_CASE("a source the user opens takes its mark from its copies")
{
	Program program;
	WalkedSource copy = privateInput("copy", "name of a");
	copy.copyOf = "a";
	program.sources.add(copy);

	SECTION("with both on the program")
	{
		program.mute.start(program.sources.walk({"a", "copy", "b"}));
		REQUIRE(program.mute.leaveMuted("a", true));
		program.changeOutside("a", false);
	}
	SECTION("with only the copy on it")
	{
		program.mute.start(program.sources.walk({"copy", "b"}));
		REQUIRE(program.mute.leaveMuted("a", true));
		REQUIRE(program.mute.holds("a"));
		program.changeOutside("a", false);
	}
	SECTION("when a walk finds it first")
	{
		program.mute.start(program.sources.walk({"a", "copy", "b"}));
		REQUIRE(program.mute.leaveMuted("a", true));
		program.sources.set("a", false);
		program.mute.walkAgain(program.sources.walk({"a", "copy", "b"}));
		program.mute.changedOutside("a", false);
	}
	CHECK(program.mute.holds("copy"));
	CHECK_FALSE(program.mute.leavesMuted("copy"));
	CHECK(program.mute.journal() == Journal{entryOf("b")});

	// One made before they opened it, and one after.
	program.sources.add(mutedCopy("old copy", "name of a"));
	program.sources.add(privateInput("new copy", "name of a"));
	program.mute.walkAgain(program.sources.walk({"old copy", "new copy"}));
	CHECK(program.mute.holds("old copy"));
	CHECK(program.mute.holds("new copy"));
	program.mute.restore(program.sources.walk({"a", "copy", "old copy", "new copy"}));
	for (const char *uuid : {"a", "copy", "old copy", "new copy"}) {
		CAPTURE(uuid);
		CHECK_FALSE(program.sources.isMuted(uuid));
	}
}

TEST_CASE("a source the user had muted takes the mark from its copies when opened")
{
	Program program;
	WalkedSource copy = privateInput("copy", "name of a");
	copy.copyOf = "a";
	program.sources.add(copy);
	program.sources.set("a", true);
	program.mute.start(program.sources.walk({"copy"}));
	REQUIRE(program.mute.leaveMuted("a", true));
	REQUIRE_FALSE(program.mute.holds("a"));
	program.changeOutside("a", false);
	CHECK_FALSE(program.mute.leavesMuted("copy"));
	program.mute.restore({});
	CHECK_FALSE(program.sources.isMuted("a"));
	CHECK_FALSE(program.sources.isMuted("copy"));
}

TEST_CASE("a source the user opens and mutes again is left muted with its copies")
{
	Program program;
	WalkedSource copy = privateInput("copy", "name of a");
	copy.copyOf = "a";
	program.sources.add(copy);
	std::vector<std::string> onProgram{"a", "copy", "b"};
	SECTION("with both changes told as one")
	{
		program.mute.start(program.sources.walk(onProgram));
		REQUIRE(program.mute.leaveMuted("a", true));
		program.changeOutside("a", true);
	}
	SECTION("with each told on its own")
	{
		program.mute.start(program.sources.walk(onProgram));
		REQUIRE(program.mute.leaveMuted("a", true));
		program.changeOutside("a", false);
		REQUIRE_FALSE(program.mute.leavesMuted("copy"));
		program.changeOutside("a", true);
	}
	SECTION("more than once")
	{
		program.mute.start(program.sources.walk(onProgram));
		REQUIRE(program.mute.leaveMuted("a", true));
		for (const bool muted : {false, true, false, true}) {
			program.changeOutside("a", muted);
			CHECK(program.mute.leavesMuted("copy") == muted);
		}
	}
	SECTION("when a walk finds it open before either is told")
	{
		program.mute.start(program.sources.walk(onProgram));
		REQUIRE(program.mute.leaveMuted("a", true));
		program.sources.set("a", false);
		program.mute.walkAgain(program.sources.walk(onProgram));
		REQUIRE_FALSE(program.mute.leavesMuted("copy"));
		program.changeOutside("a", true);
	}
	SECTION("when they had muted it before the replay")
	{
		program.sources.set("a", true);
		program.mute.start(program.sources.walk({"copy", "b"}));
		REQUIRE(program.mute.leaveMuted("a", true));
		program.changeOutside("a", false);
		program.changeOutside("a", true);
	}
	SECTION("whatever name it has by then")
	{
		program.mute.start(program.sources.walk(onProgram));
		REQUIRE(program.mute.leaveMuted("a", true));
		program.changeOutside("a", false);
		program.sources.rename("a", "new name");
		program.changeOutside("a", true);
		program.sources.add(privateInput("new copy", "new name"));
		onProgram.push_back("new copy");
	}
	SECTION("when it was removed and brought back in between")
	{
		program.mute.start(program.sources.walk(onProgram));
		REQUIRE(program.mute.leaveMuted("a", true));
		program.changeOutside("a", false);
		program.sources.remove("a");
		program.mute.walkAgain(program.sources.walk({"copy", "b"}));
		program.sources.add(audibleInput("a"));
		program.mute.walkAgain(program.sources.walk(onProgram));
		REQUIRE_FALSE(program.mute.leavesMuted("copy"));
		program.changeOutside("a", true);
	}
	CHECK_FALSE(program.mute.holds("a"));
	CHECK(program.mute.leavesMuted("copy"));
	CHECK(program.mute.journal() == Journal{entryOf("b")});

	// One from before the replay, which the source's mute did not reach.
	program.sources.add(privateInput("old copy", "name of a"));
	onProgram.push_back("old copy");
	program.mute.walkAgain(program.sources.walk(onProgram));
	for (const std::string &uuid : onProgram) {
		CAPTURE(uuid);
		CHECK(program.sources.isMuted(uuid));
	}
	program.mute.restore(program.sources.walk(onProgram));
	for (const std::string &uuid : onProgram) {
		CAPTURE(uuid);
		CHECK(program.sources.isMuted(uuid) == (uuid != "b"));
	}
}

TEST_CASE("a mark that opening the source took does not return by itself")
{
	Program program;
	program.sources.add(privateInput("copy 1", "name of a"));
	program.sources.add(privateInput("copy 2", "name of a"));
	program.mute.start(program.sources.walk({"a", "copy 1", "copy 2"}));
	REQUIRE(program.mute.leaveMuted("a", true));
	program.changeOutside("a", false);
	bool sourceMuted = false;
	SECTION("when the user mutes one of the copies")
	{
		program.changeOutside("copy 1", true);
	}
	SECTION("when they mute the source once it is taken back")
	{
		// It was gone already, but this is what they asked for last.
		CHECK_FALSE(program.mute.leaveMuted("a", false));
		program.changeOutside("a", true);
		sourceMuted = true;
	}
	SECTION("when they mute the source once it is made and taken back again")
	{
		CHECK(program.mute.leaveMuted("a", true));
		CHECK(program.mute.leaveMuted("a", false));
		program.changeOutside("a", true);
		sourceMuted = true;
	}
	CHECK_FALSE(program.mute.leavesMuted("copy 2"));
	program.mute.restore({});
	CHECK(program.sources.isMuted("a") == sourceMuted);
	CHECK_FALSE(program.sources.isMuted("copy 2"));
}

TEST_CASE("a mark given back can be taken back")
{
	Program program;
	program.sources.add(privateInput("copy", "name of a"));
	program.mute.start(program.sources.walk({"a", "copy"}));
	REQUIRE(program.mute.leaveMuted("a", true));
	program.changeOutside("a", false);
	program.changeOutside("a", true);
	CHECK_FALSE(program.mute.leaveMuted("a", true));
	CHECK(program.mute.leaveMuted("a", false));
	program.mute.restore({});
	CHECK(program.sources.isMuted("a"));
	CHECK_FALSE(program.sources.isMuted("copy"));
}

TEST_CASE("a mark that the user takes away or gives back asks for a save")
{
	Program program;
	program.sources.add(privateInput("copy 1", "name of a"));
	program.sources.add(privateInput("copy 2", "name of a"));
	program.mute.start(program.sources.walk({"a", "b", "copy 1", "copy 2"}));
	REQUIRE(program.mute.leaveMuted("a", true));
	SECTION("each time, until one is made")
	{
		for (const bool muted : {false, true, false}) {
			program.changeOutside("a", muted);
			CHECK(program.mute.marksChanged());
			CHECK(program.mute.marksChanged());
			program.mute.saved();
			CHECK_FALSE(program.mute.marksChanged());
		}
	}
	SECTION("also once the replay is over")
	{
		program.mute.restore({});
		REQUIRE_FALSE(program.mute.marksChanged());
		program.changeOutside("a", false);
		CHECK(program.mute.marksChanged());
	}
	SECTION("also when a walk finds the source open before that is told")
	{
		program.sources.set("a", false);
		program.mute.walkAgain(program.sources.walk({"a", "b", "copy 1", "copy 2"}));
		program.mute.changedOutside("a", false);
		CHECK(program.mute.marksChanged());
	}
	SECTION("whatever they do after it")
	{
		program.changeOutside("a", false);
		program.changeOutside("b", false);
		program.changeOutside("b", true);
		CHECK(program.mute.marksChanged());
		program.changeOutside("a", true);
		CHECK(program.mute.marksChanged());
	}
	SECTION("but not when both changes are told as one")
	{
		program.changeOutside("a", true);
		CHECK_FALSE(program.mute.marksChanged());
	}
	SECTION("nor for a copy or a source without a mark")
	{
		program.changeOutside("copy 1", false);
		program.changeOutside("copy 1", true);
		program.changeOutside("b", false);
		program.changeOutside("b", true);
		CHECK_FALSE(program.mute.marksChanged());
	}
	SECTION("nor for a collection that is gone")
	{
		program.changeOutside("a", false);
		REQUIRE(program.mute.marksChanged());
		SECTION("with another one loaded")
		{
			program.mute.load({}, program.sources.all());
		}
		SECTION("with none loaded yet")
		{
			program.mute.forget();
		}
		CHECK_FALSE(program.mute.marksChanged());
	}
}

TEST_CASE("a mark goes and returns without memory")
{
	if (!kAllocationFailures) {
		SKIP("allocations cannot be made to fail in this build");
	}
	const std::string original = "original whose UUID does not fit in a small string";
	const std::string copy = "z copy whose UUID does not fit in a small string";
	Program program;
	program.sources.add(audibleInput(original));
	program.sources.add(privateInput(copy, "name of " + original));
	program.mute.start(program.sources.walk({original, copy}));
	REQUIRE(program.mute.leaveMuted(original, true));
	for (const bool muted : {false, true}) {
		CAPTURE(muted);
		bool told = false;
		{
			const AllocationFailure failure(0);
			try {
				program.changeOutside(original, muted);
				told = true;
			} catch (const std::bad_alloc &) {
			}
		}
		CHECK(told);
		CHECK(program.mute.leavesMuted(copy) == muted);
	}
}

TEST_CASE("a source marked again is muted by a replay that starts as it is given back")
{
	Program program;
	program.sources.add(privateInput("copy", "name of a"));
	program.mute.start(program.sources.walk({"a", "copy"}));
	program.changeOutside("a", false);
	program.mute.leaveMuted("a", true);
	program.mute.leaveMuted("a", false);
	program.sources.onSignal = [&](const std::string &, bool) {
		program.sources.onSignal = nullptr;
		program.mute.start(program.sources.walk({"a", "copy"}));
	};
	program.mute.restore({});
	CHECK(program.mute.holds("a"));
	CHECK(program.sources.isMuted("a"));
}

TEST_CASE("a source the user opened is muted again when it is marked again")
{
	Program program;
	program.sources.add(privateInput("copy", "name of a"));
	program.mute.start(program.sources.walk({"a", "copy"}));
	program.mute.leaveMuted("a", true);
	program.changeOutside("a", false);
	bool left = true;
	const auto mark = [&] {
		CHECK(program.mute.leaveMuted("a", true));
		CHECK(program.sources.isMuted("a"));
		CHECK(program.mute.leavesMuted("a"));
		CHECK(program.mute.leavesMuted("copy"));
		CHECK(program.mute.journal().empty());
	};
	SECTION("and stays so with its copies")
	{
		mark();
	}
	SECTION("until that is taken back")
	{
		mark();
		CHECK(program.mute.leaveMuted("a", false));
		CHECK(program.sources.isMuted("a"));
		CHECK(program.mute.journal() == Journal{entryOf("a")});
		left = false;
	}
	SECTION("until they open it again")
	{
		mark();
		program.changeOutside("a", false);
		left = false;
	}
	SECTION("as often as they do both")
	{
		for (int times = 0; times < 3; ++times) {
			mark();
			program.changeOutside("a", false);
		}
		mark();
	}
	SECTION("also if they mute it themselves after that")
	{
		mark();
		program.changeOutside("a", true);
		CHECK_FALSE(program.mute.holds("a"));
	}
	SECTION("unless something opens it as it is muted")
	{
		program.sources.onSignal = [&](const std::string &uuid, bool) {
			program.sources.onSignal = nullptr;
			program.changeOutside(uuid, false);
		};
		CHECK(program.mute.leaveMuted("a", true));
		CHECK_FALSE(program.mute.leavesMuted("copy"));
		CHECK(program.mute.marksChanged());
		left = false;
	}
	program.mute.walkAgain(program.sources.walk({"a", "copy"}));
	program.mute.restore({});
	CHECK(program.sources.isMuted("a") == left);
	CHECK(program.sources.isMuted("copy") == left);
}

TEST_CASE("a marked source the user mutes stays muted")
{
	Program program;
	program.mute.start(program.sources.walk({"a", "b"}));
	program.mute.leaveMuted("a", true);
	SECTION("from what it was") {}
	SECTION("after they opened it")
	{
		program.changeOutside("a", false);
	}
	program.changeOutside("a", true);
	CHECK_FALSE(program.mute.holds("a"));
	// The dock can still show the mark as it was.
	program.mute.leaveMuted("a", false);
	program.mute.restore(program.sources.walk({"a", "b"}));
	CHECK(program.sources.isMuted("a"));
	CHECK_FALSE(program.sources.isMuted("b"));
}

TEST_CASE("a copy of a marked source the user muted is left muted too")
{
	Program program;
	program.sources.add(privateInput("copy", "name of a"));
	program.mute.start(program.sources.walk({"a"}));
	program.mute.leaveMuted("a", true);
	program.changeOutside("a", true);
	program.mute.walkAgain(program.sources.walk({"copy"}));
	CHECK(program.mute.leavesMuted("copy"));
	program.mute.restore({});
	CHECK(program.sources.isMuted("a"));
	CHECK(program.sources.isMuted("copy"));
}

TEST_CASE("a mark stays while a copy that the user did not open is held")
{
	Program program;
	program.sources.add(privateInput("copy", "name of a"));
	program.mute.start(program.sources.walk({"a", "copy"}));
	program.mute.leaveMuted("a", true);
	program.changeOutside("copy", false);
	CHECK(program.mute.leavesMuted("a"));
	CHECK_FALSE(program.mute.holds("copy"));
	// By mistake, say.
	program.changeOutside("copy", true);
	program.mute.restore({});
	CHECK(program.sources.isMuted("a"));
	CHECK(program.sources.isMuted("copy"));
}

TEST_CASE("a mark stays when the user opens the copy that the others go by")
{
	Program program;
	program.sources.add(privateInput("copy 1", "gone"));
	program.sources.add(privateInput("copy 2", "gone"));
	program.mute.start(program.sources.walk({"b", "copy 1", "copy 2"}));
	REQUIRE(program.mute.originalOf("copy 2") == "copy 1");
	program.mute.leaveMuted("copy 1", true);
	program.changeOutside("copy 1", false);
	CHECK(program.mute.leavesMuted("copy 2"));
	SECTION("while another is held")
	{
		program.mute.restore({});
		CHECK_FALSE(program.sources.isMuted("copy 1"));
		CHECK(program.sources.isMuted("copy 2"));
	}
	SECTION("until they open the last one")
	{
		program.changeOutside("copy 2", false);
		program.sources.add(privateInput("copy 3", "gone"));
		program.mute.walkAgain(program.sources.walk({"copy 1", "copy 2", "copy 3"}));
		CHECK(program.mute.holds("copy 3"));
		program.mute.restore({});
		CHECK_FALSE(program.sources.isMuted("copy 3"));
	}
}

TEST_CASE("a marked source that is gone comes back as it was left")
{
	Program program;
	program.mute.start(program.sources.walk({"a", "b"}));
	program.mute.leaveMuted("a", true);
	program.sources.remove("a");
	CHECK(program.mute.journal() == Journal{entryOf("b")});
	program.mute.changedOutside("a", false);
	CHECK(program.mute.leavesMuted("a"));
	SECTION("during the replay")
	{
		program.sources.add(mutedInput("a", "name of a"));
		program.mute.walkAgain(program.sources.walk({"a"}));
		CHECK(program.mute.leavesMuted("a"));
		program.mute.restore(program.sources.walk({"a"}));
	}
	SECTION("when it is over")
	{
		program.mute.restore({});
		program.sources.add(mutedInput("a", "name of a"));
		program.mute.walkAgain(program.sources.walk({"a"}));
	}
	CHECK(program.sources.isMuted("a"));
}

TEST_CASE("a mark ends with its replay when the next one cuts the give back")
{
	Program program;
	program.sources.add(privateInput("z copy", "name of a"));
	program.mute.start(program.sources.walk({"a", "b", "c", "z copy"}));
	program.mute.leaveMuted("a", true);
	program.sources.takeCalls();
	bool cut = false;
	program.sources.onSignal = [&](const std::string &uuid, bool muted) {
		if (uuid == "b" && !muted && !cut) {
			cut = true;
			program.mute.start(program.sources.walk({"a", "b", "c", "z copy"}));
		}
	};
	program.mute.restore({});
	REQUIRE(cut);
	CHECK(program.sources.takeCalls() == Calls{"-b", "+b"});
	CHECK(program.mute.holds("b"));
	CHECK(program.mute.holds("c"));

	SECTION("and what it left muted is the user's")
	{
		CHECK_FALSE(program.mute.holds("a"));
		CHECK_FALSE(program.mute.holds("z copy"));
		CHECK_FALSE(program.mute.leaveMuted("a", true));
	}
	SECTION("and a late word of an unmute that was undone does not open it")
	{
		program.mute.changedOutside("a", false);
	}
	SECTION("and a new copy of it is the user's too")
	{
		program.sources.add(mutedCopy("copy", "name of a"));
		program.mute.walkAgain(program.sources.walk({"copy"}));
		CHECK_FALSE(program.mute.holds("copy"));
	}
	SECTION("and the next one heard again does not hold it")
	{
		program.mute.restore({});
		program.mute.resume(program.sources.walk({"a", "b", "c", "z copy"}));
		CHECK(program.sources.takeCalls() == Calls{"-b", "-c", "+b", "+c"});
		CHECK_FALSE(program.mute.holds("a"));
		CHECK_FALSE(program.mute.holds("z copy"));
	}
	program.mute.restore({});
	CHECK(program.sources.calls == Calls{"-b", "-c"});
	CHECK(program.sources.isMuted("a"));
	CHECK(program.sources.isMuted("z copy"));
}

TEST_CASE("a copy left muted stays so when another source has taken its name")
{
	Program program;
	program.sources.add(privateInput("z copy", "name of a"));
	program.mute.start(program.sources.walk({"a", "b", "c", "z copy"}));
	program.mute.leaveMuted("a", true);
	program.sources.rename("b", "name of a");
	program.sources.onSignal = [&](const std::string &, bool) {
		program.sources.onSignal = nullptr;
		program.mute.start(program.sources.walk({"b", "z copy"}));
	};
	program.mute.restore({});
	CHECK(program.mute.holds("b"));
	CHECK_FALSE(program.mute.holds("z copy"));
	program.mute.leaveMuted("a", false);
	program.mute.restore({});
	CHECK(program.sources.isMuted("z copy"));
	CHECK_FALSE(program.sources.isMuted("b"));
}

TEST_CASE("a source the user muted stays theirs when its copies are left muted")
{
	Program program;
	program.sources.rename("b", "mic");
	program.mute.start(program.sources.walk({"a", "b"}));
	program.sources.rename("b", "mic old");
	program.sources.rename("a", "mic");
	program.sources.add(mutedCopy("copy 1", "mic"));
	program.mute.walkAgain(program.sources.walk({"copy 1"}));
	program.changeOutside("a", false);
	program.changeOutside("a", true);
	REQUIRE(program.mute.leaveMuted(program.mute.originalOf("copy 1"), true));
	program.sources.add(mutedCopy("copy 2", "mic"));
	program.mute.walkAgain(program.sources.walk({"copy 2"}));
	CHECK(program.mute.holds("copy 1"));
	CHECK_FALSE(program.mute.holds("copy 2"));
}

TEST_CASE("a copy that a mark covers again stays so when another source has its name")
{
	Program program;
	program.sources.add(privateInput("b copy", "name of a"));
	program.mute.start(program.sources.walk({"a", "b", "b copy", "c", "d"}));
	REQUIRE(program.mute.leaveMuted("a", true));
	program.changeOutside("a", false);
	program.sources.rename("d", "name of a");
	program.sources.onSignal = [&](const std::string &uuid, bool) {
		if (uuid == "b") {
			program.changeOutside("a", true);
		} else if (uuid == "c") {
			program.sources.onSignal = nullptr;
			program.mute.start(program.sources.walk({"b copy", "d"}));
		}
	};
	program.mute.restore({});
	CHECK(program.mute.holds("d"));
	CHECK_FALSE(program.mute.holds("b copy"));
	program.mute.leaveMuted("a", false);
	program.mute.restore({});
	CHECK(program.sources.isMuted("b copy"));
	CHECK_FALSE(program.sources.isMuted("d"));
}

TEST_CASE("a mark does not reach the next replay")
{
	Program program;
	program.mute.start(program.sources.walk({"a"}));
	program.mute.leaveMuted("a", true);
	program.mute.restore({});
	// Without a notice, so that only the start can forget the mark.
	program.sources.set("a", false);
	program.sources.takeCalls();
	program.mute.start(program.sources.walk({"a"}));
	CHECK_FALSE(program.mute.leavesMuted("a"));
	program.mute.restore({});
	CHECK(program.sources.calls == Calls{"+a", "-a"});
}

TEST_CASE("a source muted again while the program is given back keeps its copies muted")
{
	Program program;
	WalkedSource copy = privateInput("copy", "name of a");
	copy.copyOf = "a";
	program.sources.add(copy);
	program.mute.start(program.sources.walk({"a", "b", "copy"}));
	REQUIRE(program.mute.leaveMuted("a", true));
	program.changeOutside("a", false);
	bool startsAgain = false;
	SECTION("until all of it is") {}
	SECTION("until another replay starts")
	{
		startsAgain = true;
	}
	program.sources.takeCalls();
	program.sources.onSignal = [&](const std::string &, bool) {
		program.sources.onSignal = nullptr;
		program.changeOutside("a", true);
		if (startsAgain) {
			program.mute.start(program.sources.walk({"a", "copy"}));
			CHECK(program.mute.leavesMuted("copy"));
		}
	};
	program.mute.restore({});
	program.mute.restore({});
	CHECK(program.sources.calls == Calls{"-b"});
	CHECK(program.sources.isMuted("a"));
	CHECK(program.sources.isMuted("copy"));

	if (!startsAgain) {
		program.mute.resume(program.sources.walk({"a", "copy"}));
		CHECK(program.mute.leavesMuted("copy"));
	}
}

TEST_CASE("a copy left muted as the program is given back stays the user's")
{
	Program program;
	program.sources.add(privateInput("copy 1", "name of a"));
	program.sources.add(privateInput("copy 2", "name of a"));
	program.mute.start(program.sources.walk({"a", "copy 1", "copy 2"}));
	REQUIRE(program.mute.leaveMuted("a", true));
	program.changeOutside("a", false);
	program.sources.onSignal = [&](const std::string &, bool) {
		program.sources.onSignal = nullptr;
		program.changeOutside("a", true);
	};
	program.mute.restore({});
	REQUIRE_FALSE(program.sources.isMuted("copy 1"));
	REQUIRE(program.sources.isMuted("copy 2"));
	program.changeOutside("a", false);
	// It looks like a copy made while its source was held.
	program.mute.walkAgain(program.sources.walk({"a", "copy 2"}));
	CHECK(program.sources.isMuted("copy 2"));
}

TEST_CASE("a mark that opening the source took ends with its replay")
{
	Program program;
	program.sources.add(privateInput("copy", "name of a"));
	program.mute.start(program.sources.walk({"a", "copy"}));
	REQUIRE(program.mute.leaveMuted("a", true));
	program.changeOutside("a", false);
	SECTION("that comes to its end")
	{
		program.mute.restore({});
		program.mute.start(program.sources.walk({"a", "copy"}));
	}
	SECTION("that a load cuts, with another one before it is done")
	{
		program.sources.set("a", true);
		program.sources.set("b", true);
		program.sources.set("copy", false);
		program.sources.onSignal = [&](const std::string &, bool) {
			program.sources.onSignal = nullptr;
			program.mute.start(program.sources.walk({"a", "copy"}));
		};
		program.mute.load(Journal{entryOf("a"), entryOf("b")}, program.sources.all());
	}
	REQUIRE(program.mute.holds("a"));
	REQUIRE(program.mute.holds("copy"));
	program.changeOutside("a", false);
	program.changeOutside("a", true);
	CHECK_FALSE(program.mute.leavesMuted("copy"));
	program.mute.restore({});
	CHECK(program.sources.isMuted("a"));
	CHECK_FALSE(program.sources.isMuted("copy"));
}

TEST_CASE("a load forgets the marks of the collection before it")
{
	Program program;
	program.mute.start(program.sources.walk({"a", "b"}));
	program.mute.leaveMuted("a", true);
	program.sources.takeCalls();
	SECTION("also when a replay starts before it is done")
	{
		program.sources.onSignal = [&](const std::string &, bool) {
			program.sources.onSignal = nullptr;
			program.mute.start(program.sources.walk({"a", "b"}));
		};
		program.mute.load(Journal{entryOf("a"), entryOf("b")}, program.sources.all());
		CHECK(program.sources.calls == Calls{"-a", "+a"});
		CHECK_FALSE(program.mute.leavesMuted("a"));
		CHECK(program.mute.originalOf("b") == "b");
		CHECK(program.mute.leaveMuted("b", true));
		program.mute.restore({});
		CHECK(program.sources.calls == Calls{"-a", "+a", "-a"});
		return;
	}
	// The same sources, as the same file opened again would have them.
	program.mute.load(Journal{entryOf("a"), entryOf("b")}, program.sources.all());
	CHECK(program.sources.takeCalls() == Calls{"-a", "-b"});
	program.mute.start(program.sources.walk({"a"}));
	CHECK_FALSE(program.mute.leavesMuted("a"));
}

TEST_CASE("a mark covers no copy by a name that its source had before")
{
	Program program;
	WalkedSource copy = privateInput("copy", "name of a");
	copy.copyOf = "b";
	program.sources.add(copy);
	program.mute.start(program.sources.walk({"a", "b"}));
	const auto rename = [&] {
		program.sources.rename("a", "new name of a");
		program.sources.rename("b", "name of a");
	};
	SECTION("in the replay before")
	{
		program.mute.restore({});
		rename();
		program.mute.start(program.sources.walk({"a"}));
	}
	SECTION("in the collection before, by a replay that starts as the next one loads")
	{
		rename();
		program.sources.onSignal = [&](const std::string &, bool) {
			program.sources.onSignal = nullptr;
			program.mute.start(program.sources.walk({"a", "b"}));
		};
		program.mute.load(Journal{entryOf("a"), entryOf("b")}, program.sources.all());
	}
	REQUIRE(program.mute.leaveMuted("a", true));
	// Once there is a mark. One met before goes by its source already.
	program.mute.walkAgain(program.sources.walk({"a", "copy"}));
	CHECK(program.sources.isMuted("copy"));
	CHECK(program.mute.originalOf("copy") == "b");
	program.mute.restore({});
	CHECK(program.sources.isMuted("a"));
	CHECK_FALSE(program.sources.isMuted("b"));
	CHECK_FALSE(program.sources.isMuted("copy"));
}

TEST_CASE("a collection that goes takes its marks with it")
{
	Program program;
	program.sources.add(privateInput("z copy", "name of a"));
	program.mute.start(program.sources.walk({"a", "b", "z copy"}));
	REQUIRE(program.mute.leaveMuted("a", true));
	REQUIRE(program.mute.leavesMuted("z copy"));
	SECTION("while a replay is on air") {}
	SECTION("after the replay")
	{
		program.mute.restore({});
	}
	program.mute.forget();
	CHECK_FALSE(program.mute.leavesMuted("a"));
	CHECK(program.mute.originalOf("z copy") == "z copy");

	// The same sources, as the same file opened again would have them.
	for (const char *uuid : {"a", "b", "z copy"}) {
		program.sources.set(uuid, false);
	}
	program.sources.takeCalls();
	program.mute.start(program.sources.walk({"z copy"}));
	CHECK(program.mute.originalOf("z copy") == "z copy");
	program.mute.start(program.sources.walk({"a", "b", "z copy"}));
	CHECK_FALSE(program.mute.leavesMuted("a"));
	CHECK_FALSE(program.mute.leavesMuted("z copy"));
	program.mute.restore({});
	CHECK(program.sources.calls == Calls{"+z copy", "+a", "+b", "-a", "-b", "-z copy"});
}

TEST_CASE("a mark made without memory is made whole or not at all")
{
	if (!kAllocationFailures) {
		SKIP("allocations cannot be made to fail in this build");
	}
	const std::string original = "original whose UUID does not fit in a small string";
	const std::string copy = "z copy whose UUID does not fit in a small string";
	const bool opened = GENERATE(false, true);
	CAPTURE(opened);
	size_t failures = 0;
	bool triggered = true;
	for (size_t skip = 0; triggered; ++skip) {
		REQUIRE(skip < 1000);
		Program program;
		program.sources.add(audibleInput(original));
		WalkedSource made = privateInput(copy, "name of " + original);
		made.copyOf = original;
		program.sources.add(made);
		program.mute.start(program.sources.walk({copy}));
		if (opened) {
			program.changeOutside(original, false);
		}
		const std::vector<WalkedSource> walk = program.sources.walk({original, copy});
		program.sources.notesCalls = false;
		bool marked = false;
		{
			const AllocationFailure failure(skip);
			try {
				marked = program.mute.leaveMuted(original, true);
			} catch (const std::bad_alloc &) {
			}
			triggered = failure.triggered();
		}
		failures += marked ? 0 : 1;
		CHECK(program.mute.leavesMuted(copy) == marked);
		CHECK(program.mute.holds(original) == marked);
		CHECK(program.sources.isMuted(original) == marked);
		if (opened) {
			program.mute.walkAgain(walk);
			CHECK(program.sources.isMuted(original) == marked);
		}
		{
			// What ends the replay takes no memory to leave it muted.
			const AllocationFailure failure(0);
			program.mute.restore(walk);
			CHECK(failure.triggered());
		}
		CHECK(program.sources.isMuted(original) == marked);
		CHECK(program.sources.isMuted(copy) == marked);
	}
	CHECK(failures > 3);
}

TEST_CASE("a journal read from a file loses what names nothing and what repeats")
{
	SECTION("nothing")
	{
		CHECK(decodeMuteJournal({}).empty());
	}
	SECTION("entries with neither string")
	{
		const Journal saved{{"", ""}, {"a", "Mic"}, {"", ""}};
		CHECK(decodeMuteJournal(saved) == Journal{{"a", "Mic"}});
	}
	SECTION("entries with one of the two stay")
	{
		const Journal saved{{"a", ""}, {"", "Mic"}};
		CHECK(decodeMuteJournal(saved) == saved);
	}
	SECTION("the same UUID, with the first name it has")
	{
		const Journal saved{{"a", ""}, {"b", "Camera"}, {"a", "Mic"}, {"a", "Game"}, {"b", ""}};
		CHECK(decodeMuteJournal(saved) == Journal{{"a", "Mic"}, {"b", "Camera"}});
	}
	SECTION("the same name without a UUID")
	{
		const Journal saved{{"", "Mic"}, {"", "Camera"}, {"", "Mic"}};
		CHECK(decodeMuteJournal(saved) == Journal{{"", "Mic"}, {"", "Camera"}});
	}
	SECTION("the same name with other UUIDs is another source")
	{
		const Journal saved{{"a", "Mic"}, {"", "Mic"}, {"b", "Mic"}};
		CHECK(decodeMuteJournal(saved) == saved);
	}
}

TEST_CASE("the journal comes back from the file as it was, whatever the names")
{
	const std::vector<std::string> names{" Mic ",
					     "Mic",
					     "mic",
					     "Mic, \"Camera\"; {a}: [b]\\",
					     "one\ntwo\tthree",
					     "a",
					     "b",
					     "C\xC3\xA1mara 1 \xF0\x9F\x8E\xA4",
					     "\x01\x7F",
					     "../%s%n",
					     std::string(5000, 'x')};
	FakeSources sources;
	std::vector<std::string> uuids;
	for (const std::string &name : names) {
		uuids.push_back("uuid " + std::to_string(uuids.size()));
		WalkedSource source = audibleInput(uuids.back());
		source.name = name;
		sources.add(source);
	}
	ProgramMute mute(sources);
	mute.start(sources.walk(uuids));
	const Journal journal = mute.journal();
	REQUIRE(journal.size() == names.size());
	CHECK(decodeMuteJournal(journal) == journal);

	// And each name finds its source in a duplicate of the collection.
	LoadedCollection duplicate;
	for (const std::string &name : names) {
		duplicate.sources.add(mutedInput("copy of " + name, name));
	}
	duplicate.load(journal);
	for (const std::string &name : names) {
		CAPTURE(name);
		CHECK_FALSE(duplicate.sources.isMuted("copy of " + name));
	}
}

TEST_CASE("a load gives back what the file left muted")
{
	LoadedCollection collection;
	collection.sources.add(mutedInput("a", "Mic"));
	collection.sources.add(mutedInput("b", "Camera"));
	collection.sources.add(mutedInput("c", "Game"));
	CHECK(collection.load({{"b", "Camera"}, {"a", "Mic"}}));
	CHECK(collection.sources.calls == Calls{"-a", "-b"});
	CHECK(collection.sources.isMuted("c"));
	CHECK(collection.mute.journal().empty());
}

TEST_CASE("a journaled source is found by its UUID whatever its name")
{
	LoadedCollection collection;
	collection.sources.add(mutedInput("other", "Mic"));

	SECTION("renamed since")
	{
		collection.sources.add(mutedInput("a", "Commentary"));
		collection.load({{"a", "Mic"}});
		CHECK(collection.sources.calls == Calls{"-a"});
	}
	SECTION("saved without one")
	{
		collection.sources.add(mutedInput("a", "Commentary"));
		collection.load({{"a", ""}});
		CHECK(collection.sources.calls == Calls{"-a"});
	}
	SECTION("no longer muted, which leaves nothing to look for")
	{
		collection.sources.add(audibleInput("a"));
		collection.load({{"a", "Mic"}});
		CHECK(collection.sources.calls.empty());
	}
	CHECK(collection.sources.isMuted("other"));
}

TEST_CASE("a journaled source whose UUID is gone is found by its name")
{
	LoadedCollection collection;
	collection.sources.add(mutedInput("new", "Mic"));
	collection.sources.add(mutedInput("camera", "Camera"));

	Journal saved;
	SECTION("in a duplicate of the collection")
	{
		saved = {{"old", "Mic"}};
	}
	SECTION("with a UUID that no source can have")
	{
		saved = {{std::string(100'000, 'n'), "Mic"}};
	}
	SECTION("with the start of a UUID")
	{
		saved = {{"ne", "Mic"}};
	}
	SECTION("saved without a UUID")
	{
		saved = {{"", "Mic"}};
	}
	SECTION("when two entries give the name")
	{
		// One was renamed during the replay, and another took its name and was muted too.
		saved = {{"old", "Mic"}, {"older", "Mic"}};
	}
	SECTION("when another entry has the source's UUID")
	{
		saved = {{"old", "Mic"}, {"new", "Commentary"}};
	}
	CHECK(collection.load(saved));
	CHECK(collection.sources.calls == Calls{"-new"});
	CHECK(collection.sources.isMuted("camera"));
}

TEST_CASE("a journal entry that names no source plainly gives nothing back")
{
	LoadedCollection collection;
	Journal saved{{"old", "Mic"}};

	SECTION("two have the name")
	{
		collection.sources.add(mutedInput("a", "Mic"));
		collection.sources.add(mutedInput("b", "Mic"));
	}
	SECTION("three have the name")
	{
		collection.sources.add(mutedInput("a", "Mic"));
		collection.sources.add(mutedInput("b", "Mic"));
		collection.sources.add(mutedInput("c", "Mic"));
	}
	SECTION("two have the name and one is not muted")
	{
		WalkedSource heard = audibleInput("a");
		heard.name = "Mic";
		collection.sources.add(heard);
		collection.sources.add(mutedInput("b", "Mic"));
	}
	SECTION("the name is not exact")
	{
		collection.sources.add(mutedInput("a", "mic"));
		collection.sources.add(mutedInput("b", "Mic 2"));
		collection.sources.add(mutedInput("c", "Mi"));
	}
	SECTION("the name is another source's UUID")
	{
		collection.sources.add(mutedInput("Mic", "Camera"));
	}
	SECTION("the UUID is another source's name")
	{
		collection.sources.add(mutedInput("a", "old"));
	}
	SECTION("neither the entry nor the source has a name")
	{
		collection.sources.add(mutedInput("a", ""));
		saved = {{"old", ""}};
	}
	SECTION("neither the entry nor the source has a UUID")
	{
		collection.sources.add(mutedInput("", "Camera"));
		saved = {{"", "Mic"}};
	}
	CHECK(collection.load(saved));
	CHECK(collection.sources.calls.empty());
	CHECK(collection.mute.journal().empty());
}

TEST_CASE("a load only gives back public inputs")
{
	LoadedCollection collection;
	WalkedSource scene = mutedInput("scene", "Mic");
	scene.input = false;
	collection.sources.add(scene);
	WalkedSource copy = mutedInput("copy", "Mic");
	copy.isPrivate = true;
	collection.sources.add(copy);
	collection.load({{"scene", "Scene"}, {"copy", "Copy"}, {"old", "Mic"}});
	CHECK(collection.sources.calls.empty());

	// Nor do the others keep the name from being the input's alone.
	collection.sources.add(mutedInput("a", "Mic"));
	SECTION("whose name is found")
	{
		collection.load({{"old", "Mic"}});
		CHECK(collection.sources.calls == Calls{"-a"});
	}
	SECTION("but not by an entry whose UUID one of them has")
	{
		collection.load({{"scene", "Mic"}, {"copy", "Mic"}});
		CHECK(collection.sources.calls.empty());
	}
}

TEST_CASE("a load asks for a save until one is made")
{
	LoadedCollection collection;
	collection.sources.add(mutedInput("a", "Mic"));

	SECTION("after giving something back")
	{
		CHECK(collection.load({{"a", "Mic"}}));
		CHECK(collection.mute.restore({}));
		collection.mute.saved();
		CHECK_FALSE(collection.mute.restore({}));
	}
	SECTION("also when nothing in the journal was found")
	{
		CHECK(collection.load({{"gone", "Gone"}}));
	}
	SECTION("not when the journal was empty")
	{
		CHECK_FALSE(collection.load({}));
		CHECK_FALSE(collection.mute.restore({}));
	}
	SECTION("not when its entries said nothing")
	{
		CHECK_FALSE(collection.load({{"", ""}}));
	}
	CHECK(collection.mute.journal().empty());
}

TEST_CASE("a load forgets the collection before it")
{
	Program program;
	program.sources.set("c", true);
	program.mute.start(program.sources.walk({"a", "b", "c"}));
	program.mute.saved();
	program.sources.takeCalls();

	SECTION("while a replay is on air")
	{
		CHECK_FALSE(program.mute.load({}, program.sources.all()));
		CHECK(program.sources.calls.empty());
	}
	SECTION("after the replay")
	{
		CHECK(program.mute.restore({}));
		program.sources.takeCalls();
		CHECK_FALSE(program.mute.load({}, program.sources.all()));
	}

	CHECK(program.mute.journal().empty());
	program.mute.walkAgain(program.sources.walk({"d"}));
	CHECK_FALSE(program.mute.restore({}));
	CHECK(program.sources.calls.empty());

	// What was the user's in the replay before is not in the next one.
	program.sources.set("c", false);
	program.mute.start(program.sources.walk({"c"}));
	CHECK(program.sources.calls == Calls{"+c"});
}

TEST_CASE("a collection that goes is forgotten without giving anything back")
{
	Program program;
	program.sources.set("c", true);
	program.mute.start(program.sources.walk({"a", "b", "c"}));
	program.mute.saved();
	program.sources.takeCalls();

	bool mutesInFile = true;
	size_t allocations = 0;
	{
		const tapeloop::test::AllocationCounter counter;
		program.mute.forget();
		program.mute.walkAgain({});
		allocations = counter.count();
	}
	// The replay went with the collection, so a source that comes now is not muted.
	program.mute.walkAgain(program.sources.walk({"d"}));
	{
		const tapeloop::test::AllocationCounter counter;
		mutesInFile = program.mute.restore({});
		allocations += counter.count();
	}
	CHECK_FALSE(mutesInFile);
	CHECK(program.sources.calls.empty());
	CHECK(program.mute.journal().empty());
	if (tapeloop::test::kExactAllocationCounts) {
		CHECK(allocations == 0);
	}

	// What was the user's in the replay before is not in the next one.
	program.sources.set("c", false);
	program.mute.start(program.sources.walk({"c"}));
	CHECK(program.sources.calls == Calls{"+c"});
}

TEST_CASE("a source without a name in the file has no copies")
{
	LoadedCollection collection;
	collection.sources.add(mutedInput("a", ""));
	collection.sources.add(mutedCopy("other", ""));
	collection.load(Journal{{"a", ""}});
	collection.mute.walkAgain(collection.sources.walk({"other"}));
	CHECK(collection.sources.calls == Calls{"-a"});
}

TEST_CASE("a copy that was the user's before a load is not after it")
{
	Program program;
	WalkedSource copy = privateInput("copy", "name of b");
	copy.muted = true;
	program.sources.add(copy);
	program.mute.start(program.sources.walk({"copy"}));

	program.sources.set("a", true);
	program.sources.set("b", true);
	program.sources.onSignal = [&](const std::string &uuid, bool) {
		if (uuid == "a") {
			program.mute.walkAgain(program.sources.walk({"copy"}));
		}
	};
	program.mute.load(Journal{entryOf("a"), entryOf("b")}, program.sources.all());
	CHECK(program.sources.calls == Calls{"-a", "-b", "-copy"});
}

TEST_CASE("a collection loaded with the journal of a replay on air is given back")
{
	// Renaming the collection saves it during the replay and loads the copy.
	Program program;
	program.mute.start(program.sources.walk({"a", "b"}));
	const Journal saved = program.mute.journal();
	program.mute.saved();
	program.sources.takeCalls();

	SECTION("with the replay still on")
	{
		CHECK(program.mute.load(saved, program.sources.all()));
		CHECK(program.sources.calls == Calls{"-a", "-b"});
	}
	SECTION("with the replay ended by then")
	{
		const std::vector<WalkedSource> loaded = program.sources.all();
		program.mute.restore({});
		for (const WalkedSource &source : loaded) {
			program.sources.add(source);
		}
		program.sources.takeCalls();
		CHECK(program.mute.load(saved, program.sources.all()));
		CHECK(program.sources.calls == Calls{"-a", "-b"});
	}
	CHECK(program.mute.journal().empty());
}

TEST_CASE("a mute changed while a load gives others back stays as it was set")
{
	Program program;
	program.sources.set("a", true);
	program.sources.set("b", true);
	program.sources.onSignal = [&](const std::string &uuid, bool) {
		if (uuid == "a") {
			CHECK(program.mute.journal() == Journal{entryOf("b")});
			program.changeOutside("b", true);
			// Heard in the file, and muted by the user since.
			program.sources.set("c", true);
		}
	};
	program.mute.load(Journal{entryOf("a"), entryOf("b"), entryOf("c")}, program.sources.all());
	CHECK(program.sources.calls == Calls{"-a"});
	CHECK(program.sources.isMuted("b"));
	CHECK(program.sources.isMuted("c"));
}

TEST_CASE("a replay that starts while a load gives the program back mutes all of it")
{
	Program program;
	program.sources.set("a", true);
	program.sources.set("b", true);
	program.sources.onSignal = [&](const std::string &, bool) {
		program.sources.onSignal = nullptr;
		program.mute.start(program.sources.walk({"a", "b", "c"}));
	};
	program.mute.load(Journal{entryOf("a"), entryOf("b"), entryOf("c")}, program.sources.all());
	CHECK(program.sources.takeCalls() == Calls{"-a", "+a", "+c"});
	CHECK(program.mute.journal() == Journal{entryOf("a"), entryOf("b"), entryOf("c")});
	program.mute.restore({});
	CHECK(program.sources.calls == Calls{"-a", "-b", "-c"});
}

TEST_CASE("a load that runs out of memory can be made again")
{
	if (!kAllocationFailures) {
		SKIP("allocations cannot be made to fail in this build");
	}
	bool failed = true;
	for (size_t skip = 0; failed; ++skip) {
		REQUIRE(skip < 1000);
		LoadedCollection collection;
		collection.sources.add(mutedInput("a", "the microphone of the commentator"));
		collection.sources.add(mutedInput("b", "the microphone of the crowd"));
		collection.sources.add(mutedInput("c", "the music of the breaks"));
		const Journal saved{{"a", "the microphone of the commentator"}, {"old", "the microphone of the crowd"}};
		const std::vector<WalkedSource> sources = collection.sources.all();
		failed = false;
		{
			const AllocationFailure failure(skip);
			try {
				collection.mute.load(saved, sources);
			} catch (const std::bad_alloc &) {
				failed = true;
			}
		}
		if (failed) {
			CHECK(collection.sources.calls.empty());
			CHECK(collection.mute.journal().empty());
			CHECK(collection.mute.restore({}));
			CHECK(collection.mute.load(saved, sources));
		}
		CHECK(collection.sources.calls == Calls{"-a", "-b"});
		CHECK(collection.mute.restore({}));
	}
}

TEST_CASE("a load that runs out of memory keeps what is held")
{
	if (!kAllocationFailures) {
		SKIP("allocations cannot be made to fail in this build");
	}
	Program program;
	program.mute.start(program.sources.walk({"a", "b"}));
	const std::vector<WalkedSource> sources = program.sources.all();
	const Journal saved{entryOf("a")};
	{
		const AllocationFailure failure;
		CHECK_THROWS_AS(program.mute.load(saved, sources), std::bad_alloc);
	}
	CHECK(program.mute.journal() == Journal{entryOf("a"), entryOf("b")});
	program.mute.restore({});
	CHECK_FALSE(program.sources.isMuted("a"));
	CHECK_FALSE(program.sources.isMuted("b"));
}

TEST_CASE("a source the user mutes without memory left is not given back")
{
	if (!kAllocationFailures) {
		SKIP("allocations cannot be made to fail in this build");
	}
	const std::string uuid = "a source whose UUID does not fit in a small string";
	Program program;
	program.sources.add(audibleInput(uuid));
	program.mute.start(program.sources.walk({uuid}));
	program.sources.set(uuid, true);
	{
		const AllocationFailure failure;
		program.mute.changedOutside(uuid, true);
		CHECK_FALSE(failure.triggered());
	}
	program.mute.walkAgain(program.sources.walk({uuid}));
	program.mute.restore({});
	CHECK(program.sources.isMuted(uuid));
}

TEST_CASE("a replay that runs out of memory leaves nothing muted behind")
{
	if (!kAllocationFailures) {
		SKIP("allocations cannot be made to fail in this build");
	}
	const std::string first = "a source whose UUID does not fit in a small string";
	const std::string second = "b source whose UUID does not fit in a small string";
	const std::string copy = "c copy whose UUID does not fit in a small string";
	size_t failures = 0;
	for (const bool atTheEnd : {false, true}) {
		bool triggered = true;
		for (size_t skip = 0; triggered; ++skip) {
			REQUIRE(skip < 1000);
			Program program;
			program.sources.add(audibleInput(first));
			program.sources.add(audibleInput(second));
			program.sources.add(mutedCopy(copy, "name of " + first));
			const std::vector<WalkedSource> walk = program.sources.walk({first, second});
			const std::vector<WalkedSource> last = program.sources.walk({copy, second});
			program.sources.notesCalls = false;
			const auto play = [&] {
				program.mute.start(walk);
				program.mute.walkAgain(last);
			};
			if (atTheEnd) {
				program.mute.start(walk);
			}
			{
				const AllocationFailure failure(skip);
				try {
					atTheEnd ? static_cast<void>(program.mute.restore(last)) : play();
				} catch (const std::bad_alloc &) {
					CHECK_FALSE(atTheEnd);
				}
				triggered = failure.triggered();
			}
			failures += triggered ? 1 : 0;
			const bool started = atTheEnd || program.sources.isMuted(first);
			if (!atTheEnd) {
				for (const MuteJournalEntry &entry : program.mute.journal()) {
					CHECK(program.sources.isMuted(entry.uuid));
				}
				program.mute.restore({});
			}
			CHECK_FALSE(program.sources.isMuted(first));
			CHECK_FALSE(program.sources.isMuted(second));
			CHECK(program.mute.journal().empty());
			// The copy can take another call.
			program.mute.restore(last);
			CHECK(program.sources.isMuted(copy) == !started);
		}
	}
	CHECK(failures > 10);
}

TEST_CASE("a late walk that runs out of memory gives back the copies it got to")
{
	if (!kAllocationFailures) {
		SKIP("allocations cannot be made to fail in this build");
	}
	const std::string first = "first copy whose UUID does not fit in a small string";
	const std::string second = "second copy whose UUID does not fit in a small string";
	size_t halfDone = 0;
	bool triggered = true;
	for (size_t skip = 0; triggered; ++skip) {
		REQUIRE(skip < 1000);
		Program program;
		program.mute.start(program.sources.walk({"a"}));
		program.mute.restore({});
		program.sources.add(mutedCopy(first, "name of a"));
		program.sources.add(mutedCopy(second, "name of a"));
		const std::vector<WalkedSource> late = program.sources.walk({first, second});
		program.sources.notesCalls = false;
		bool threw = false;
		{
			const AllocationFailure failure(skip);
			try {
				program.mute.walkAgain(late);
			} catch (const std::bad_alloc &) {
				threw = true;
			}
			triggered = failure.triggered();
		}
		CHECK_FALSE(threw);
		if (!program.sources.isMuted(first) && program.sources.isMuted(second)) {
			++halfDone;
		}
		program.mute.walkAgain(late);
		CHECK_FALSE(program.sources.isMuted(first));
		CHECK_FALSE(program.sources.isMuted(second));
	}
	CHECK(halfDone > 0);
}

// Comparing every entry with every other would take minutes. Processor time, so that other
// programs do not count.
TEST_CASE("a hundred thousand sources do not hang a load or a walk")
{
	constexpr size_t kCount = 100'000;
	FakeSources collection;
	std::vector<WalkedSource> sources;
	for (size_t i = 0; i < kCount; ++i) {
		const std::string number = std::to_string(i);
		sources.push_back(audibleInput("new " + number));
		sources.back().name = "name " + number;
	}
	ProgramMute mute(collection);
	std::clock_t start = 0;

	SECTION("a load that finds every source by its name")
	{
		Journal saved;
		for (WalkedSource &source : sources) {
			source.muted = true;
			collection.add(source);
			saved.push_back({"old " + source.uuid, source.name});
			saved.push_back({"", source.name});
			saved.push_back(saved.front());
		}
		start = std::clock();
		mute.load(saved, sources);
		CHECK(collection.calls.size() == kCount);
	}
	SECTION("a walk that finds a private copy of every source")
	{
		std::vector<WalkedSource> copies;
		for (const WalkedSource &source : sources) {
			collection.add(source);
			copies.push_back(source);
			copies.back().uuid = "copy of " + source.uuid;
			copies.back().isPrivate = true;
			copies.back().muted = true;
			collection.add(copies.back());
		}
		mute.start(sources);
		start = std::clock();
		mute.walkAgain(copies);
		mute.restore({});
		CHECK(collection.calls.size() == 3 * kCount);
	}
	CHECK((std::clock() - start) / CLOCKS_PER_SEC < 20);
}
