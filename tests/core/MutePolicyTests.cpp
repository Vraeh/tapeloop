// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "core/MutePolicy.hpp"

#include "AllocationCounter.hpp"

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <cstdint>
#include <ctime>
#include <functional>
#include <map>
#include <new>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

using tapeloop::AirMoment;
using tapeloop::decodeMuteJournal;
using tapeloop::KeptSource;
using tapeloop::KeptSources;
using tapeloop::matchKeptSources;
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
			state = {.name = {}, .muted = source->second.muted};
			try {
				state->name = source->second.name;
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

KeptSource entryToKeep(const std::string &uuid)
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

	// A replay that keeps these sources, as a list saved with their UUIDs says.
	void startKeeping(const std::vector<std::string> &walked, const std::vector<std::string> &kept)
	{
		std::vector<KeptSource> list;
		for (const std::string &uuid : kept) {
			list.push_back(entryToKeep(uuid));
		}
		mute.start(sources.walk(walked), std::move(list), sources.all());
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

TEST_CASE("a kept source is not selected to be muted")
{
	const WalkedSource mic = audibleInput("mic");
	const WalkedSource camera = audibleInput("camera");
	const KeptSources kept{.uuids = {"mic"}, .names = {"name of mic", ""}, .copies = {}};
	std::vector<WalkedSource> walk{mic, camera};

	SECTION("alone")
	{
		CHECK(selectMutes(walk, kept).toMute == std::vector<WalkedSource>{camera});
	}
	SECTION("nor its private copies")
	{
		walk.push_back(privateInput("copy", "name of mic"));
		CHECK(selectMutes(walk, kept).toMute == std::vector<WalkedSource>{camera});
	}
	SECTION("but another public one with its name is")
	{
		walk.push_back(audibleInput("other"));
		walk.back().name = "name of mic";
		CHECK(selectMutes(walk, kept).toMute == std::vector<WalkedSource>{camera, walk.back()});
	}
	SECTION("but a private one without a name is")
	{
		walk.push_back(privateInput("nameless", ""));
		CHECK(selectMutes(walk, kept).toMute == std::vector<WalkedSource>{camera, walk.back()});
	}
	SECTION("and is told apart when it was muted")
	{
		walk.front().muted = true;
		const MuteSelection selection = selectMutes(walk, kept);
		CHECK(selection.toMute == std::vector<WalkedSource>{camera});
		CHECK(selection.alreadyMuted == std::vector<WalkedSource>{walk.front()});
	}
}

TEST_CASE("a kept source is found again by its UUID or by its name")
{
	WalkedSource scene = audibleInput("scene");
	scene.input = false;
	const std::vector<WalkedSource> sources{audibleInput("mic"), audibleInput("camera"), scene,
						privateInput("copy", "name of mic")};
	const auto match = [&](const KeptSource &entry) {
		return matchKeptSources(std::vector<KeptSource>{entry}, sources);
	};

	SECTION("by its UUID, with the name it has now")
	{
		const KeptSources kept = match({"mic", "name of camera"});
		CHECK(kept.uuids == std::set<std::string>{"mic"});
		CHECK(kept.names == std::set<std::string>{"name of mic"});
	}
	SECTION("by its name when nothing has the UUID, which stays")
	{
		const KeptSources kept = match({"old", "name of mic"});
		CHECK(kept.uuids == std::set<std::string>{"mic", "old"});
		CHECK(kept.names == std::set<std::string>{"name of mic"});
	}
	SECTION("by its name when it was saved without a UUID")
	{
		CHECK(match({"", "name of mic"}).uuids == std::set<std::string>{"mic"});
	}
	SECTION("not by the name of a scene or of nothing")
	{
		CHECK(match({"old", "name of scene"}).uuids == std::set<std::string>{"old"});
		CHECK(match({"old", "name of old"}).uuids == std::set<std::string>{"old"});
	}
	SECTION("not by a name when a source of another kind has the UUID")
	{
		CHECK(match({"scene", "name of mic"}).uuids == std::set<std::string>{"scene"});
		CHECK(match({"copy", "name of camera"}).uuids == std::set<std::string>{"copy"});
	}
	SECTION("not by a name that two have")
	{
		std::vector<WalkedSource> shared = sources;
		shared[1].name = "name of mic";
		const std::vector<KeptSource> list{{"old", "name of mic"}};
		const KeptSources kept = matchKeptSources(list, shared);
		CHECK(kept.uuids == std::set<std::string>{"old"});
		CHECK(kept.names.empty());
	}
	SECTION("and its copies by the name it was saved with, when no other has it")
	{
		const std::set<std::string> both{"commentary", "name of mic"};
		CHECK(match({"mic", "commentary"}).names == both);
		CHECK(match({"old", "commentary"}).names == std::set<std::string>{"commentary"});
		CHECK(match({"", "commentary"}).names == std::set<std::string>{"commentary"});
		CHECK(match({"old", "name of scene"}).names == std::set<std::string>{"name of scene"});
		CHECK(match({"old", ""}).names.empty());
	}
	SECTION("and its copies by the names it had before, when no other has them")
	{
		CHECK(match({"mic", "name of mic", {"commentary", "name of camera"}}).names ==
		      std::set<std::string>{"commentary", "name of mic"});
		const KeptSources gone = match({"old", "", {"commentary", "name of camera"}});
		CHECK(gone.uuids == std::set<std::string>{"old"});
		CHECK(gone.names == std::set<std::string>{"commentary"});
	}
	SECTION("each entry of the list on its own")
	{
		const std::vector<KeptSource> list{{"camera", ""}, {"", ""}, {"old", "name of mic"}, {"camera", ""}};
		const KeptSources kept = matchKeptSources(list, sources);
		CHECK(kept.uuids == std::set<std::string>{"camera", "mic", "old"});
		CHECK(kept.names == std::set<std::string>{"name of camera", "name of mic"});
	}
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

TEST_CASE("a replay leaves what is kept as it is")
{
	Program program;
	program.sources.add(privateInput("copy of a", "name of a"));
	program.sources.add(privateInput("copy of b", "name of b"));

	SECTION("a source and the copies studio mode shows of it")
	{
		program.startKeeping({"a", "b"}, {"a"});
		CHECK(program.mute.journal() == Journal{entryOf("b")});
		program.mute.walkAgain(program.sources.walk({"copy of a", "copy of b"}));
		program.mute.restore({});
		CHECK(program.sources.calls == Calls{"+b", "+copy of b", "-b", "-copy of b"});
	}
	SECTION("a copy, when its source is not in the program")
	{
		program.startKeeping({"copy of a", "copy of b"}, {"a"});
		CHECK(program.sources.calls == Calls{"+copy of b"});
	}
	SECTION("a copy from before its source was renamed")
	{
		program.sources.rename("a", "commentary");
		program.startKeeping({"copy of a", "a", "b"}, {"a"});
		CHECK(program.sources.calls == Calls{"+b"});
	}
	SECTION("a copy from before its source was removed")
	{
		program.sources.remove("a");
		program.startKeeping({"copy of a", "b"}, {"a"});
		CHECK(program.sources.calls == Calls{"+b"});
	}
	SECTION("but not a copy whose name another source has taken since")
	{
		program.sources.rename("a", "commentary");
		program.sources.rename("c", "name of a");
		program.startKeeping({"copy of a", "a", "b"}, {"a"});
		CHECK(program.sources.calls == Calls{"+copy of a", "+b"});
	}
	SECTION("a source that goes live later")
	{
		program.startKeeping({"b"}, {"a"});
		program.mute.walkAgain(program.sources.walk({"a", "b", "c"}));
		CHECK(program.sources.calls == Calls{"+b", "+c"});
	}
	SECTION("a source the user mutes and opens")
	{
		program.sources.set("a", true);
		program.startKeeping({"a", "b"}, {"a", "c"});
		program.changeOutside("a", false);
		program.changeOutside("c", true);
		program.mute.walkAgain(program.sources.walk({"a", "b", "c"}));
		program.mute.restore(program.sources.walk({"a", "b", "c"}));
		CHECK(program.sources.calls == Calls{"+b", "-b"});
		CHECK_FALSE(program.sources.isMuted("a"));
		CHECK(program.sources.isMuted("c"));
	}
}

TEST_CASE("a copy of a kept source renamed during the replay is kept")
{
	Program program;
	program.startKeeping({"a", "b"}, {"a"});
	program.sources.rename("a", "commentary");
	program.sources.add(privateInput("old copy", "name of a"));
	program.sources.add(privateInput("new copy", "commentary"));
	program.mute.walkAgain(program.sources.walk({"old copy", "new copy", "b"}));
	CHECK(program.sources.calls == Calls{"+b"});
}

TEST_CASE("a copy of a source that took the name of a kept one is muted")
{
	Program program;
	program.sources.add(privateInput("old copy", "name of a"));

	SECTION("met by a walk")
	{
		program.startKeeping({"a", "b", "old copy"}, {"a"});
	}
	SECTION("nowhere in the program")
	{
		program.startKeeping({"a", "old copy"}, {"a"});
	}
	SECTION("added during the replay")
	{
		program.sources.remove("b");
		program.startKeeping({"a", "old copy"}, {"a"});
		program.sources.add(audibleInput("b"));
		program.mute.walkAgain(program.sources.walk({"b"}));
	}
	program.sources.takeCalls();

	program.sources.rename("a", "commentary");
	program.sources.rename("b", "name of a");
	program.sources.add(privateInput("copy of a", "commentary"));
	program.sources.add(privateInput("copy of b", "name of a"));
	// The one met when the name was the kept one's is still taken for its copy.
	program.mute.walkAgain(program.sources.walk({"copy of a", "copy of b", "old copy"}));
	CHECK(program.sources.takeCalls() == Calls{"+copy of b"});

	// Nor is it muted, or the other opened, once nothing has the name.
	program.sources.rename("b", "game");
	program.mute.walkAgain(program.sources.walk({"copy of a", "copy of b", "old copy"}));
	CHECK(program.sources.calls.empty());
}

TEST_CASE("a source added with the name of a kept one is muted with its copy")
{
	Program program;
	program.sources.remove("b");
	program.startKeeping({"a"}, {"a"});
	program.sources.rename("a", "commentary");

	WalkedSource added = audibleInput("b");
	added.name = "name of a";
	program.sources.add(added);
	program.sources.add(privateInput("copy of b", "name of a"));
	program.mute.walkAgain(program.sources.walk({"a", "copy of b", "b"}));
	CHECK(program.sources.calls == Calls{"+copy of b", "+b"});
}

TEST_CASE("a name the list has for a source that is gone can be taken by another")
{
	Program program;
	program.sources.add(privateInput("old copy", "commentary"));
	program.mute.start(program.sources.walk({"old copy"}), {{"", "commentary"}}, program.sources.all());
	program.sources.rename("b", "commentary");
	program.sources.add(privateInput("copy of b", "commentary"));
	program.mute.walkAgain(program.sources.walk({"old copy", "copy of b"}));
	CHECK(program.sources.calls == Calls{"+copy of b"});
}

TEST_CASE("only another input takes the name of a kept source")
{
	Program program;
	WalkedSource scene = audibleInput("scene");
	scene.name = "name of a";
	scene.input = false;
	program.sources.add(scene);
	program.sources.add(privateInput("private", "commentary"));
	program.startKeeping({"a", "scene", "private"}, {"a"});
	program.sources.rename("a", "commentary");
	program.mute.walkAgain({});
	program.sources.takeCalls();

	program.sources.rename("a", "microphone");
	program.sources.add(privateInput("first copy", "name of a"));
	program.sources.add(privateInput("second copy", "commentary"));
	program.mute.walkAgain(program.sources.walk({"first copy", "second copy", "scene"}));
	CHECK(program.sources.calls.empty());
}

TEST_CASE("the replay on air goes on keeping what it began with")
{
	Program program;
	program.startKeeping({"a", "b"}, {"a"});
	program.startKeeping({"a", "b"}, {"b"});
	program.mute.walkAgain(program.sources.walk({"a", "b"}));
	program.mute.start(program.sources.walk({"a", "b"}));
	CHECK(program.sources.takeCalls() == Calls{"+b"});
	program.mute.restore({});
	CHECK(program.sources.takeCalls() == Calls{"-b"});

	program.sources.add(privateInput("copy", "name of b"));
	program.startKeeping({"a", "b", "copy"}, {"b"});
	program.mute.restore({});
	CHECK(program.sources.takeCalls() == Calls{"+a", "-a"});

	program.mute.start(program.sources.walk({"a", "b", "copy"}));
	CHECK(program.sources.calls == Calls{"+a", "+b", "+copy"});
}

TEST_CASE("a source that comes during the replay is only kept by its UUID")
{
	Program program;
	program.sources.remove("a");
	program.startKeeping({"b"}, {"a"});

	WalkedSource added = audibleInput("new");
	added.name = "name of a";
	program.sources.add(added);
	// As OBS recreates it when its removal is undone.
	program.sources.add(audibleInput("a"));
	program.sources.add(privateInput("copy", "name of a"));
	program.mute.walkAgain(program.sources.walk({"new", "a", "copy"}));
	CHECK(program.sources.calls == Calls{"+b", "+new"});
}

TEST_CASE("a replay that cuts in while the program is given back opens what it keeps")
{
	Program program;
	program.sources.add(mutedCopy("copy", "name of b"));
	program.mute.start(program.sources.walk({"a", "b", "c", "d"}));
	program.sources.takeCalls();
	std::vector<std::string> walked{"a", "b", "c"};
	Calls expected;

	SECTION("the source")
	{
		expected = {"-a", "-b", "+a"};
	}
	SECTION("a copy made while it was muted")
	{
		walked = {"b", "copy"};
		expected = {"-a", "-b", "-copy"};
	}
	SECTION("a copy, with the source out of the program")
	{
		walked = {"copy"};
		expected = {"-a", "-copy"};
	}

	program.sources.onSignal = [&](const std::string &, bool) {
		program.sources.onSignal = nullptr;
		program.startKeeping(walked, {"b"});
	};
	program.mute.restore({});
	CHECK(program.sources.calls == expected);
}

TEST_CASE("a replay that ends while it opens what it keeps gives back all the rest")
{
	Program program;
	program.mute.start(program.sources.walk({"a", "b", "c", "d"}));
	program.sources.takeCalls();
	program.sources.onSignal = [&](const std::string &uuid, bool) {
		if (uuid == "a") {
			program.startKeeping({"b", "c"}, {"b", "c"});
		} else if (uuid == "b") {
			program.sources.onSignal = nullptr;
			program.mute.restore({});
			program.sources.set("c", true);
		}
	};
	program.mute.restore({});
	CHECK(program.sources.calls == Calls{"-a", "-b", "-c", "-d"});
}

TEST_CASE("a kept source gone while it was to be opened is opened when it comes back")
{
	Program program;
	program.mute.start(program.sources.walk({"a", "b", "c"}));
	program.sources.onSignal = [&](const std::string &uuid, bool) {
		if (uuid == "a") {
			program.startKeeping({"b", "c"}, {"b", "c"});
		} else if (uuid == "b") {
			program.sources.onSignal = nullptr;
			program.sources.remove("c");
		}
	};
	program.mute.restore({});
	program.sources.add(mutedInput("c", "name of c"));
	program.sources.takeCalls();
	program.mute.walkAgain(program.sources.walk({"b", "c"}));
	CHECK(program.sources.calls == Calls{"-c"});
}

TEST_CASE("a kept source that goes between two looks is opened when it comes back")
{
	// The source is removed on another thread after one of the looks of the replay that keeps
	// it, or after none. Gives how many there were, and whether it is muted once it is back.
	const auto play = [](int goesAfter) {
		Program program;
		program.mute.start(program.sources.walk({"a", "b"}));
		int looks = 0;
		program.sources.onRead = [&](const std::string &uuid) {
			if (program.mute.holds("a") || uuid != "b") {
				return;
			}
			if (++looks == goesAfter) {
				program.sources.remove("b");
			}
		};
		program.sources.onSignal = [&](const std::string &uuid, bool) {
			if (uuid == "a") {
				program.startKeeping({"b"}, {"b"});
			}
		};
		program.mute.restore({});
		program.sources.onRead = nullptr;
		program.sources.add(mutedInput("b", "name of b"));
		program.mute.walkAgain(program.sources.walk({"b"}));
		return std::pair(looks, program.sources.isMuted("b"));
	};

	const int looks = play(0).first;
	REQUIRE(looks > 1);
	for (int goesAfter = 1; goesAfter < looks; ++goesAfter) {
		CHECK_FALSE(play(goesAfter).second);
	}
}

TEST_CASE("a replay that cuts in while another mutes the program mutes nothing it keeps")
{
	Program program;
	program.sources.onSignal = [&](const std::string &, bool) {
		program.sources.onSignal = nullptr;
		program.mute.restore({});
		program.startKeeping({"d"}, {"b"});
	};
	program.mute.start(program.sources.walk({"a", "b", "c"}));
	CHECK(program.sources.calls == Calls{"+a", "-a", "+d", "+c"});
}

TEST_CASE("a load gives back what the journal names, kept or not")
{
	Program program;
	program.startKeeping({"a"}, {"b"});
	program.sources.takeCalls();
	program.sources.set("b", true);
	program.mute.load(Journal{entryOf("a"), entryOf("b")}, program.sources.all());
	CHECK(program.sources.calls == Calls{"-a", "-b"});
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

TEST_CASE("the next collection's replay does not keep what the one before did")
{
	Program program;
	program.startKeeping({"a", "b"}, {"a"});
	program.sources.takeCalls();

	SECTION("forgotten")
	{
		program.mute.forget();
	}
	SECTION("loaded over")
	{
		CHECK_FALSE(program.mute.load({}, {}));
	}

	// Off air a walk only gives back.
	program.mute.walkAgain(program.sources.walk({"a", "c"}));
	CHECK(program.sources.calls.empty());
	program.mute.start(program.sources.walk({"a", "c"}));
	CHECK(program.sources.calls == Calls{"+a", "+c"});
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

TEST_CASE("a replay that runs out of memory mutes the rest on the next walk and nothing it keeps")
{
	if (!kAllocationFailures) {
		SKIP("allocations cannot be made to fail in this build");
	}
	const std::string mic = "a source whose UUID does not fit in a small string";
	const std::string copy = "b copy whose UUID does not fit in a small string";
	const std::string game = "c source whose UUID does not fit in a small string";
	const std::string music = "d source whose UUID does not fit in a small string";
	size_t failures = 0;
	size_t unmuted = 0;
	for (const bool startsAgain : {false, true}) {
		bool triggered = true;
		for (size_t skip = 0; triggered; ++skip) {
			REQUIRE(skip < 1000);
			Program program;
			program.sources.add(audibleInput(mic));
			program.sources.add(privateInput(copy, "name of " + mic));
			program.sources.add(audibleInput(game));
			program.sources.add(audibleInput(music));
			const std::vector<WalkedSource> walk = program.sources.walk({copy, mic, game, music});
			std::vector<KeptSource> list{{mic, ""}, {"old", "name of " + game}};
			std::vector<WalkedSource> all = program.sources.all();
			program.sources.notesCalls = false;
			bool keptMuted = false;
			program.sources.onSignal = [&](const std::string &uuid, bool) {
				keptMuted = keptMuted || uuid != music;
			};
			{
				const AllocationFailure failure(skip);
				try {
					program.mute.start(walk, std::move(list), std::move(all));
				} catch (const std::bad_alloc &) {
					++failures;
				}
				triggered = failure.triggered();
			}
			if (!program.sources.isMuted(music)) {
				++unmuted;
			}
			if (startsAgain) {
				// Its list comes too late for this replay.
				program.mute.start(walk, {{music, ""}}, program.sources.all());
			} else {
				program.mute.walkAgain(walk);
			}
			CHECK_FALSE(keptMuted);
			CHECK(program.sources.isMuted(music));
		}
	}
	CHECK(failures > 20);
	CHECK(unmuted > 20);
}

TEST_CASE("a replay that cuts in without the memory to match its list mutes nothing it keeps")
{
	if (!kAllocationFailures) {
		SKIP("allocations cannot be made to fail in this build");
	}
	Program program;
	program.sources.onSignal = [&](const std::string &, bool) {
		program.sources.onSignal = nullptr;
		program.mute.restore({});
		std::vector<KeptSource> list{entryToKeep("b")};
		std::vector<WalkedSource> all = program.sources.all();
		const AllocationFailure failure;
		CHECK_THROWS_AS(program.mute.start({}, std::move(list), std::move(all)), std::bad_alloc);
	};
	program.mute.start(program.sources.walk({"a", "b", "c"}));
	CHECK(program.sources.takeCalls() == Calls{"+a", "-a"});
	program.mute.walkAgain(program.sources.walk({"a", "b", "c"}));
	CHECK(program.sources.calls == Calls{"+a", "+c"});
}

TEST_CASE("a list that was never matched is not the next replay's")
{
	if (!kAllocationFailures) {
		SKIP("allocations cannot be made to fail in this build");
	}
	Program program;
	std::vector<KeptSource> list{entryToKeep("a")};
	{
		const AllocationFailure failure;
		CHECK_THROWS_AS(program.mute.start({}, std::move(list), {}), std::bad_alloc);
	}
	program.mute.restore({});
	program.mute.start(program.sources.walk({"a", "b"}));
	CHECK(program.sources.calls == Calls{"+a", "+b"});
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
	SECTION("a replay that keeps every source, by its name, and a private copy of each")
	{
		std::vector<KeptSource> list;
		std::vector<WalkedSource> copies;
		for (const WalkedSource &source : sources) {
			collection.add(source);
			list.push_back({"old " + source.uuid, source.name});
			copies.push_back(source);
			copies.back().uuid = "copy of " + source.uuid;
			copies.back().isPrivate = true;
			collection.add(copies.back());
		}
		start = std::clock();
		mute.start(sources, std::move(list), std::vector(sources));
		mute.walkAgain(copies);
		CHECK(collection.calls.empty());
	}
	CHECK((std::clock() - start) / CLOCKS_PER_SEC < 20);
}
