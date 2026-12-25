// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "core/MutePolicy.hpp"

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <cstdint>
#include <string>
#include <vector>

using tapeloop::AirMoment;
using tapeloop::MuteSelection;
using tapeloop::ProgramMuteRules;
using tapeloop::selectMutes;
using tapeloop::soundsUnlessMuted;
using tapeloop::WalkedSource;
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

} // namespace

TEST_CASE("the program is cut when the way in starts and back when the way back starts")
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
