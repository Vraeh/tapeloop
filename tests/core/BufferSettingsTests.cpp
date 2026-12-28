// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "core/BufferSettings.hpp"

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <cmath>
#include <cstdint>
#include <limits>
#include <map>
#include <optional>
#include <string>
#include <vector>

using namespace std::chrono_literals;
using tapeloop::AirAudioMode;
using tapeloop::AirMediaKind;
using tapeloop::BufferSettings;
using tapeloop::ReplayAudioSource;
using tapeloop::ReplayResolution;
using tapeloop::ResolutionMode;
using tapeloop::SavedSequenceEntry;
using tapeloop::SavedSettings;
using tapeloop::SavedSource;
using tapeloop::SequenceEntry;
using tapeloop::SourceIdentity;
using tapeloop::SourceSettings;

TEST_CASE("buffer settings start from the defaults")
{
	const BufferSettings settings;
	CHECK(settings.length == 60s);
	CHECK(settings.resolution.mode == ResolutionMode::Canvas);
	CHECK(settings.startWithOutputs);
	CHECK_FALSE(settings.forceH264);
	CHECK(settings.replayVolumeDb == 0.0);
	CHECK_FALSE(settings.slowMotionAudio);
	CHECK(settings.replayTracks == 0b111111);
	CHECK(settings.selectedSources().empty());
}

TEST_CASE("per source overrides take the place of the global settings")
{
	BufferSettings settings;
	settings.length = 90s;
	settings.resolution = {ResolutionMode::Fixed, 720};
	settings.sources["a"] = {true, 30s, ReplayResolution{ResolutionMode::Output, 1080}, std::nullopt};
	settings.sources["b"] = {true, std::nullopt, std::nullopt, std::nullopt};
	settings.sources["c"] = {false, 120s, std::nullopt, std::nullopt};

	CHECK(settings.lengthFor("a") == 30s);
	CHECK(settings.resolutionFor("a").mode == ResolutionMode::Output);
	CHECK(settings.lengthFor("b") == 90s);
	CHECK(settings.resolutionFor("b").height == 720);
	CHECK(settings.lengthFor("unknown") == 90s);
	CHECK(settings.selectedSources() == std::vector<std::string>{"a", "b"});
}

TEST_CASE("encoders prefer HEVC unless the settings keep replays in H.264")
{
	BufferSettings settings;
	CHECK(settings.encoderPreferences().preferHevc);
	settings.forceH264 = true;
	CHECK_FALSE(settings.encoderPreferences().preferHevc);
}

TEST_CASE("the settings pass the chosen encoder and the other-adapter choice on")
{
	BufferSettings settings;
	CHECK(settings.encoderPreferences().chosen.empty());
	CHECK(settings.encoderPreferences().otherAdapters);
	settings.replayEncoder = "obs_qsv11_v2";
	settings.allowOtherAdapters = false;
	CHECK(settings.encoderPreferences().chosen == "obs_qsv11_v2");
	CHECK_FALSE(settings.encoderPreferences().otherAdapters);
}

TEST_CASE("buffer settings survive a save and a load")
{
	BufferSettings settings;
	settings.length = 45s;
	settings.resolution = {ResolutionMode::Output, 1080};
	settings.startWithOutputs = false;
	settings.forceH264 = true;
	settings.replayEncoder = "obs_nvenc_hevc_tex";
	settings.allowOtherAdapters = false;
	settings.showAdvanced = true;
	settings.playerPlace = tapeloop::PlayerPlace::Window;
	settings.playerShows = tapeloop::PlayerShows::Controls;
	settings.playerGeometry = "AdnQywADAAA=";
	settings.bufferMemoryMiB = 2048;
	settings.decodedCacheMiB = 1024;
	settings.replayVolumeDb = -4.5;
	settings.slowMotionAudio = true;
	settings.replayTracks = 0b100010;
	settings.sources["a"] = {true, 120s, ReplayResolution{ResolutionMode::Fixed, 2160}, std::nullopt};
	settings.sources["b"] = {false, std::nullopt, ReplayResolution{ResolutionMode::Canvas, 1080}, std::nullopt};
	settings.sources["c"] = {true, std::nullopt, std::nullopt, std::nullopt};

	const SavedSettings saved = tapeloop::saveSettings(settings);
	CHECK(saved.version == tapeloop::kSettingsVersion);
	CHECK(saved.lengthSeconds == 45);
	CHECK(saved.resolution == "output");
	CHECK(saved.showAdvanced);
	CHECK(saved.playerPlace == "window");
	CHECK(saved.playerShows == "controls");
	REQUIRE(saved.sources.size() == 3);
	CHECK(saved.sources[0].uuid == "a");
	CHECK(saved.sources[0].resolution == "fixed");
	CHECK(saved.sources[0].height == 2160);
	CHECK_FALSE(saved.sources[2].lengthSeconds);

	const std::optional<BufferSettings> loaded = tapeloop::loadSettings(saved);
	REQUIRE(loaded);
	CHECK(*loaded == settings);

	// A memory budget below nothing is the automatic one.
	SavedSettings negative = saved;
	negative.bufferMemoryMiB = -1;
	CHECK(tapeloop::loadSettings(negative)->bufferMemoryMiB == 0);
}

TEST_CASE("no replay audio source is chosen until someone picks one")
{
	BufferSettings settings;
	CHECK_FALSE(settings.replayAudio.chosen());

	settings.replayAudio = {"mic", "Mic/Aux"};
	SavedSettings saved = tapeloop::saveSettings(settings);
	CHECK(saved.replayAudioSource == "mic");
	CHECK(saved.replayAudioSourceName == "Mic/Aux");
	std::optional<BufferSettings> loaded = tapeloop::loadSettings(saved);
	REQUIRE(loaded);
	CHECK(loaded->replayAudio.chosen());
	CHECK(*loaded == settings);

	// A name alone chooses nothing.
	saved.replayAudioSource.clear();
	loaded = tapeloop::loadSettings(saved);
	REQUIRE(loaded);
	CHECK(loaded->replayAudio == ReplayAudioSource{});
}

TEST_CASE("a replay with its audio mutes the program unless saved otherwise")
{
	BufferSettings settings;
	CHECK(settings.airAudioMode == AirAudioMode::MuteProgram);
	SavedSettings saved = tapeloop::saveSettings(settings);
	CHECK(saved.airAudioMode == "mute_program");
	CHECK(tapeloop::loadSettings(saved) == settings);

	settings.airAudioMode = AirAudioMode::PlayOver;
	saved = tapeloop::saveSettings(settings);
	CHECK(saved.airAudioMode == "play_over");
	CHECK(tapeloop::loadSettings(saved) == settings);

	// Settings saved before it, or by a later build with a mode this one does not know.
	for (const char *unknown : {"", "duck", "PLAY_OVER"}) {
		CAPTURE(unknown);
		saved.airAudioMode = unknown;
		const std::optional<BufferSettings> loaded = tapeloop::loadSettings(saved);
		REQUIRE(loaded);
		CHECK(loaded->airAudioMode == AirAudioMode::MuteProgram);
	}
}

TEST_CASE("a replay audio source whose UUID is gone is found by its name when that is clear")
{
	ReplayAudioSource chosen{"old-mic", "Mic"};

	SECTION("one input with audio has the name")
	{
		CHECK(tapeloop::matchReplayAudioByName(chosen, {{"desktop", "Desktop", false, true},
								{"new-mic", "Mic", false, true}}));
		CHECK(chosen == ReplayAudioSource{"new-mic", "Mic"});
	}
	SECTION("the UUID wins over the name")
	{
		CHECK_FALSE(tapeloop::matchReplayAudioByName(chosen, {{"new-mic", "Mic", false, true},
								      {"old-mic", "Renamed", false, true}}));
		CHECK(chosen.uuid == "old-mic");
	}
	SECTION("a source without audio does not count")
	{
		CHECK_FALSE(tapeloop::matchReplayAudioByName(chosen, {{"camera", "Mic", true, false}}));
		CHECK(chosen == ReplayAudioSource{"old-mic", "Mic"});
		CHECK(tapeloop::matchReplayAudioByName(chosen, {{"new-mic", "Mic", false, true},
								{"camera", "Mic", true, false}}));
		CHECK(chosen.uuid == "new-mic");
	}
	SECTION("two or more inputs with audio have the name")
	{
		std::vector<SourceIdentity> sources = {{"first", "Mic", false, true}, {"second", "Mic", true, true}};
		CHECK_FALSE(tapeloop::matchReplayAudioByName(chosen, sources));
		sources.push_back({"third", "Mic", false, true});
		CHECK_FALSE(tapeloop::matchReplayAudioByName(chosen, sources));
		CHECK(chosen == ReplayAudioSource{"old-mic", "Mic"});
	}
	SECTION("nothing has the name")
	{
		CHECK_FALSE(tapeloop::matchReplayAudioByName(chosen, {{"desktop", "Desktop", false, true}}));
		CHECK_FALSE(tapeloop::matchReplayAudioByName(chosen, {}));
		CHECK(chosen == ReplayAudioSource{"old-mic", "Mic"});
	}
	SECTION("none is chosen, or its name is not known")
	{
		ReplayAudioSource none{"", "Mic"};
		CHECK_FALSE(tapeloop::matchReplayAudioByName(none, {{"new-mic", "Mic", false, true}}));
		CHECK_FALSE(none.chosen());
		ReplayAudioSource unnamed{"old-mic", ""};
		CHECK_FALSE(tapeloop::matchReplayAudioByName(unnamed, {{"unnamed", "", false, true}}));
		CHECK(unnamed.uuid == "old-mic");
	}
}

TEST_CASE("the size of the decoded cache is loaded within what any computer allows")
{
	CHECK(BufferSettings{}.decodedCacheMiB == 512);
	SavedSettings saved = tapeloop::saveSettings(BufferSettings{});
	CHECK(saved.decodedCacheMiB == 512);
	for (const int64_t low : {int64_t{127}, int64_t{0}, int64_t{-1}, std::numeric_limits<int64_t>::min()}) {
		saved.decodedCacheMiB = low;
		CHECK(tapeloop::loadSettings(saved)->decodedCacheMiB == 128);
	}
	// A computer with less memory bounds a larger one where it is used, and keeps it for
	// the computer it was set on.
	for (const int64_t kept : {int64_t{128}, int64_t{200}, int64_t{4096}, std::numeric_limits<int64_t>::max()}) {
		saved.decodedCacheMiB = kept;
		const std::optional<BufferSettings> loaded = tapeloop::loadSettings(saved);
		REQUIRE(loaded);
		CHECK(loaded->decodedCacheMiB == kept);
		CHECK(tapeloop::saveSettings(*loaded).decodedCacheMiB == kept);
	}
}

TEST_CASE("the mini player is in the dock with controls and picture unless saved otherwise")
{
	SavedSettings saved = tapeloop::saveSettings(BufferSettings{});
	CHECK(saved.playerPlace == "dock");
	CHECK(saved.playerShows == "both");
	saved.playerShows = "picture";
	CHECK(tapeloop::loadSettings(saved)->playerShows == tapeloop::PlayerShows::Picture);
	// Settings saved before the mini player, or by a later build with a choice this one
	// does not know.
	saved.playerPlace.clear();
	saved.playerShows.clear();
	std::optional<BufferSettings> loaded = tapeloop::loadSettings(saved);
	CHECK(loaded->playerPlace == tapeloop::PlayerPlace::Dock);
	CHECK(loaded->playerShows == tapeloop::PlayerShows::Both);
	saved.playerPlace = "floating";
	saved.playerShows = "everything";
	loaded = tapeloop::loadSettings(saved);
	CHECK(loaded->playerPlace == tapeloop::PlayerPlace::Dock);
	CHECK(loaded->playerShows == tapeloop::PlayerShows::Both);
	CHECK(loaded->playerGeometry.empty());
}

TEST_CASE("settings of another version are not loaded")
{
	SavedSettings saved = tapeloop::saveSettings(BufferSettings{});
	saved.version = 2;
	CHECK_FALSE(tapeloop::loadSettings(saved));
	saved.version = 0;
	CHECK_FALSE(tapeloop::loadSettings(saved));
}

TEST_CASE("loaded settings are brought back into range")
{
	SavedSettings saved;
	saved.lengthSeconds = 5;
	saved.resolution = "sideways";
	saved.height = 1080;
	saved.sources.push_back({"a", "Camera", true, 100'000, std::string("fixed"), 999, std::nullopt});
	saved.sources.push_back({"b", "", true, -40, std::string("fixed"), std::nullopt, std::nullopt});
	saved.sources.push_back({"", "Nameless", true, std::nullopt, std::nullopt, std::nullopt, std::nullopt});

	const std::optional<BufferSettings> loaded = tapeloop::loadSettings(saved);
	REQUIRE(loaded);
	CHECK(loaded->length == 10s);
	CHECK(loaded->resolution.mode == ResolutionMode::Canvas);
	REQUIRE(loaded->sources.size() == 2);
	CHECK(loaded->sources.at("a").length == 300s);
	CHECK(loaded->sources.at("a").resolution->mode == ResolutionMode::Canvas);
	CHECK(loaded->sources.at("b").length == 10s);
	CHECK(loaded->sources.at("b").resolution->mode == ResolutionMode::Canvas);

	saved.lengthSeconds = INT64_MAX;
	CHECK(tapeloop::loadSettings(saved)->length == 300s);
	saved.lengthSeconds = INT64_MIN;
	CHECK(tapeloop::loadSettings(saved)->length == 10s);
}

TEST_CASE("a replay volume is brought back into range")
{
	constexpr double kInfinity = std::numeric_limits<double>::infinity();
	const auto loaded = [](double db) {
		SavedSettings saved;
		saved.replayVolumeDb = db;
		return tapeloop::loadSettings(saved)->replayVolumeDb;
	};
	CHECK(loaded(-96.0) == -96.0);
	CHECK(loaded(-96.1) == -96.0);
	CHECK(loaded(-kInfinity) == -96.0);
	CHECK(loaded(12.0) == 12.0);
	CHECK(loaded(12.1) == 12.0);
	CHECK(loaded(kInfinity) == 12.0);
	CHECK(loaded(std::numeric_limits<double>::quiet_NaN()) == 0.0);
}

TEST_CASE("a replay plays on every track when the saved ones are not tracks of OBS")
{
	const auto loaded = [](int64_t tracks) {
		SavedSettings saved;
		saved.replayTracks = tracks;
		return tapeloop::loadSettings(saved)->replayTracks;
	};
	CHECK(loaded(0) == 0);
	CHECK(loaded(0b100000) == 0b100000);
	CHECK(loaded(0b111111) == 0b111111);
	for (const int64_t tracks : {int64_t{-1}, int64_t{0b1000000}, int64_t{1} << 32,
				     std::numeric_limits<int64_t>::min(), std::numeric_limits<int64_t>::max()}) {
		CAPTURE(tracks);
		CHECK(loaded(tracks) == 0b111111);
	}
}

TEST_CASE("a replay plays at the fader of its source times the replay volume")
{
	BufferSettings settings;
	const auto gain = [&](double db, float fader) {
		settings.replayVolumeDb = db;
		return settings.replayLevel(fader).gain;
	};
	const auto isAbout = [](float value, double expected) {
		return std::abs(static_cast<double>(value) - expected) < 1e-5;
	};
	CHECK(gain(0.0, 1.0f) == 1.0f);
	CHECK(gain(0.0, 0.25f) == 0.25f);
	CHECK(isAbout(gain(-6.0, 1.0f), 0.501187));
	CHECK(isAbout(gain(6.0, 0.25f), 0.498816));
	CHECK(isAbout(gain(-6.0, 0.501187f), 0.251189));
	// The advanced audio properties of OBS raise a source above full scale.
	CHECK(isAbout(gain(12.0, 2.0f), 7.962143));

	// Silent at the bottom, as OBS's faders, and just above it only very low.
	CHECK(gain(-96.0, 1.0f) == 0.0f);
	CHECK(gain(-95.9, 1.0f) > 0.0f);

	constexpr float kMost = std::numeric_limits<float>::max();
	constexpr float kInfinity = std::numeric_limits<float>::infinity();
	for (const float fader : {0.0f, -1.0f, -kInfinity, kInfinity, std::numeric_limits<float>::quiet_NaN()}) {
		CAPTURE(fader);
		CHECK(gain(0.0, fader) == 0.0f);
		CHECK(gain(-96.0, fader) == 0.0f);
	}
	CHECK(gain(12.0, kMost) == 0.0f);
	// A volume that was never loaded is bounded as well.
	CHECK(gain(200.0, 1.0f) == gain(12.0, 1.0f));
	CHECK(gain(std::numeric_limits<double>::quiet_NaN(), 1.0f) == 1.0f);

	CHECK_FALSE(settings.replayLevel(1.0f).slowMotion);
	settings.slowMotionAudio = true;
	CHECK(settings.replayLevel(1.0f).slowMotion);
}

TEST_CASE("a replay goes on air with a fade and no intro or outro by default")
{
	const BufferSettings settings;
	CHECK_FALSE(settings.air.intro.present());
	CHECK_FALSE(settings.air.outro.present());
	CHECK(settings.air.into.name.empty());
	CHECK(settings.air.into.duration == 300ms);
	CHECK(settings.air.back.name.empty());
	CHECK(settings.air.back.duration == 300ms);

	// A kind without its file shows nothing.
	tapeloop::AirMedia media{AirMediaKind::Video, "", 3s};
	CHECK_FALSE(media.present());
	media.path = "intro.mp4";
	CHECK(media.present());
}

TEST_CASE("on-air settings survive a save and a load")
{
	BufferSettings settings;
	settings.air.intro = {AirMediaKind::Video, "C:/Clips/intro.mov", 3s};
	settings.air.into = {"Stinger", 1200ms};
	settings.air.outro = {AirMediaKind::Image, "C:/Clips/sponsor.png", 4500ms};
	settings.air.back = {"Luma Wipe", 800ms};

	const SavedSettings saved = tapeloop::saveSettings(settings);
	CHECK(saved.intro.kind == "video");
	CHECK(saved.intro.path == "C:/Clips/intro.mov");
	CHECK(saved.into.name == "Stinger");
	CHECK(saved.into.durationMs == 1200);
	CHECK(saved.outro.kind == "image");
	CHECK(saved.outro.imageMs == 4500);
	CHECK(saved.back.durationMs == 800);

	const std::optional<BufferSettings> loaded = tapeloop::loadSettings(saved);
	REQUIRE(loaded);
	CHECK(loaded->air == settings.air);

	CHECK(tapeloop::saveSettings(BufferSettings{}).intro.kind == "none");
}

TEST_CASE("loaded on-air settings are brought back into range")
{
	SavedSettings saved;
	saved.intro = {"slideshow", "show.json", 3000};
	saved.into = {"Fade", 0};
	saved.outro = {"image", "logo.png", INT64_MAX};
	saved.back = {"Cut", INT64_MAX};

	const std::optional<BufferSettings> loaded = tapeloop::loadSettings(saved);
	REQUIRE(loaded);
	CHECK(loaded->air.intro.kind == AirMediaKind::None);
	CHECK(loaded->air.into.duration == 50ms);
	CHECK(loaded->air.outro.imageTime == 60s);
	CHECK(loaded->air.back.duration == 20s);

	saved.outro.imageMs = -5;
	CHECK(tapeloop::loadSettings(saved)->air.outro.imageTime == 500ms);
}

TEST_CASE("buffer lengths and fixed heights stay within what the dock offers")
{
	CHECK(tapeloop::clampBufferLength(1s) == 10s);
	CHECK(tapeloop::clampBufferLength(61s) == 61s);
	CHECK(tapeloop::clampBufferLength(1h) == 300s);
	for (const uint32_t height : {360u, 480u, 720u, 1080u, 2160u}) {
		CHECK(tapeloop::isFixedHeight(height));
	}
	CHECK_FALSE(tapeloop::isFixedHeight(0));
	CHECK_FALSE(tapeloop::isFixedHeight(1440));
}

TEST_CASE("settings of a UUID that is gone move to the one source with its saved name")
{
	BufferSettings settings;
	settings.sources["old-camera"] = {true, 30s, std::nullopt, std::nullopt};
	settings.sources["old-wide"] = {false, std::nullopt, ReplayResolution{ResolutionMode::Fixed, 720},
					std::nullopt};
	settings.sources["kept"] = {true, std::nullopt, std::nullopt, std::nullopt};
	const std::map<std::string, std::string> names = {{"old-camera", "Camera"},
							  {"old-wide", "Wide"},
							  {"kept", "Kept"}};
	const std::vector<SourceIdentity> sources = {{"new-camera", "Camera"},
						     {"new-wide", "Wide"},
						     {"kept", "Kept"},
						     {"other", "Other"}};

	const auto moves = tapeloop::matchSourcesByName(settings, names, sources);
	CHECK(moves == std::map<std::string, std::string>{{"old-camera", "new-camera"}, {"old-wide", "new-wide"}});
	CHECK(settings.sources.size() == 3);
	CHECK(settings.sources.at("new-camera") == SourceSettings{true, 30s, std::nullopt, std::nullopt});
	CHECK(settings.sources.at("new-wide").resolution == ReplayResolution{ResolutionMode::Fixed, 720});
	CHECK(settings.sources.at("kept").selected);
}

TEST_CASE("a saved name matches nothing when the choice is not clear")
{
	const std::map<std::string, std::string> names = {{"gone", "Camera"},
							  {"also-gone", "Camera"},
							  {"unnamed", ""},
							  {"lost", "Lost"}};

	SECTION("two sources share the name")
	{
		BufferSettings settings;
		settings.sources["gone"] = {true, std::nullopt, std::nullopt, std::nullopt};
		const auto moves =
			tapeloop::matchSourcesByName(settings, names, {{"first", "Camera"}, {"second", "Camera"}});
		CHECK(moves.empty());
		CHECK(settings.sources.contains("gone"));
	}

	SECTION("two missing UUIDs claim the same source")
	{
		BufferSettings settings;
		settings.sources["gone"] = {true, std::nullopt, std::nullopt, std::nullopt};
		settings.sources["also-gone"] = {false, 30s, std::nullopt, std::nullopt};
		const auto moves = tapeloop::matchSourcesByName(settings, names, {{"camera", "Camera"}});
		CHECK(moves.empty());
		CHECK(settings.sources.size() == 2);
	}

	SECTION("the source with the name has settings of its own")
	{
		BufferSettings settings;
		settings.sources["gone"] = {true, 30s, std::nullopt, std::nullopt};
		settings.sources["camera"] = {false, std::nullopt, std::nullopt, std::nullopt};
		const auto moves = tapeloop::matchSourcesByName(settings, names, {{"camera", "Camera"}});
		CHECK(moves.empty());
		CHECK_FALSE(settings.sources.at("camera").selected);
		CHECK(settings.sources.contains("gone"));
	}

	SECTION("no name was saved, or no source has it")
	{
		BufferSettings settings;
		settings.sources["unnamed"] = {true, std::nullopt, std::nullopt, std::nullopt};
		settings.sources["lost"] = {true, std::nullopt, std::nullopt, std::nullopt};
		settings.sources["unknown"] = {true, std::nullopt, std::nullopt, std::nullopt};
		const auto moves = tapeloop::matchSourcesByName(settings, names, {{"camera", ""}, {"x", "Camera"}});
		CHECK(moves.empty());
		CHECK(settings.sources.size() == 3);
	}
}

TEST_CASE("activation of sources off air is global with a per source override")
{
	BufferSettings settings;
	CHECK_FALSE(settings.activateFor("a"));
	settings.sources["a"].activateOffAir = true;
	settings.sources["b"].selected = true;
	CHECK(settings.activateFor("a"));
	CHECK_FALSE(settings.activateFor("b"));

	settings.activateOffAir = true;
	settings.sources["c"].activateOffAir = false;
	CHECK(settings.activateFor("b"));
	CHECK_FALSE(settings.activateFor("c"));
	CHECK(settings.activateFor("unknown"));

	const auto loaded = tapeloop::loadSettings(tapeloop::saveSettings(settings));
	REQUIRE(loaded);
	CHECK(*loaded == settings);
	CHECK(loaded->sources.at("a").activateOffAir == true);
	CHECK_FALSE(loaded->sources.at("b").activateOffAir.has_value());
}

TEST_CASE("only a capturable source takes the settings of a name, but any source counts as present")
{
	BufferSettings settings;
	settings.sources["gone"] = {true, std::nullopt, std::nullopt, std::nullopt};
	settings.sources["audio"] = {false, 30s, std::nullopt, std::nullopt};
	const std::map<std::string, std::string> names = {{"gone", "Mic"}, {"audio", "Mic"}};

	SECTION("no capturable source has the name")
	{
		const auto moves = tapeloop::matchSourcesByName(settings, names, {{"audio", "Mic", false}});
		CHECK(moves.empty());
		CHECK(settings.sources.contains("gone"));
	}
	SECTION("a capturable source has it")
	{
		// Were the audio input taken as missing, it would claim the camera too and
		// neither would move.
		const auto moves = tapeloop::matchSourcesByName(settings, names,
								{{"audio", "Mic", false}, {"camera", "Mic", true}});
		CHECK(moves == std::map<std::string, std::string>{{"gone", "camera"}});
	}
	CHECK(settings.sources.at("audio").length == 30s);
}

TEST_CASE("the dock's list survives a save and a load in its order")
{
	BufferSettings settings;
	settings.sequence = {{"wide", true}, {"camera", false}, {"goal", true}};

	const SavedSettings saved = tapeloop::saveSettings(settings);
	REQUIRE(saved.sequence.size() == 3);
	CHECK(saved.sequence[1].uuid == "camera");
	CHECK_FALSE(saved.sequence[1].shown);

	const auto loaded = tapeloop::loadSettings(saved);
	REQUIRE(loaded);
	CHECK(loaded->sequence == settings.sequence);

	// Settings saved before the list was kept have none.
	SavedSettings older = saved;
	older.sequence.clear();
	CHECK(tapeloop::loadSettings(older)->sequence.empty());
}

TEST_CASE("a saved list entry without a UUID or listed twice is left out")
{
	SavedSettings saved;
	saved.sequence = {SavedSequenceEntry{"", "Nameless", false}, SavedSequenceEntry{"camera", "Camera", false},
			  SavedSequenceEntry{"wide", "Wide", true}, SavedSequenceEntry{"camera", "Camera", true}};

	const auto loaded = tapeloop::loadSettings(saved);
	REQUIRE(loaded);
	CHECK(loaded->sequence == std::vector<SequenceEntry>{{"camera", false}, {"wide", true}});
}

TEST_CASE("the dock's list keeps the sources found and moves a gone UUID by its name")
{
	const std::map<std::string, std::string> names = {{"old-camera", "Camera"},
							  {"deleted", "Deleted"},
							  {"twin-a", "Twin"},
							  {"held", "Wide"},
							  {"audio-name", "Mic"}};
	const std::vector<SourceIdentity> sources = {{"new-camera", "Camera"}, {"kept", "Kept"}, {"twin-1", "Twin"},
						     {"twin-2", "Twin"},       {"wide", "Wide"}, {"mic", "Mic", false},
						     {"added", "Added"}};
	std::vector<SequenceEntry> sequence = {{"deleted", true},     {"old-camera", false}, {"twin-a", false},
					       {"kept", false},       {"held", false},       {"wide", true},
					       {"audio-name", false}, {"mic", false}};

	tapeloop::matchSequenceByName(sequence, names, sources);
	// The deleted source finds no name; the twins' name is not clear; Wide is listed
	// already; the only source named Mic cannot capture. A source added since the save
	// is not listed: the sequence adds it at the end.
	CHECK(sequence ==
	      std::vector<SequenceEntry>{{"new-camera", false}, {"kept", false}, {"wide", true}, {"mic", false}});
}

TEST_CASE("two gone list entries with one name both find nothing")
{
	std::vector<SequenceEntry> sequence = {{"gone", false}, {"also-gone", true}, {"kept", true}};
	tapeloop::matchSequenceByName(sequence, {{"gone", "Camera"}, {"also-gone", "Camera"}},
				      {{"camera", "Camera"}, {"kept", "Kept"}});
	CHECK(sequence == std::vector<SequenceEntry>{{"kept", true}});
}
