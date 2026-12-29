// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "../core/StoredReplays.hpp"
#include "ObsFixture.hpp"
#include "ProgramScenes.hpp"
#include "UiTasks.hpp"
#include "ViewComputer.hpp"

#include "core/BufferSettings.hpp"
#include "core/FileIo.hpp"
#include "core/ReplayPlayerState.hpp"
#include "core/ReplayWriter.hpp"
#include "obs/AirAudio.hpp"
#include "obs/AirComposition.hpp"
#include "obs/CaptureManager.hpp"
#include "obs/ProgramMuter.hpp"
#include "obs/ReplaySource.hpp"
#include "obs/SequencePlayer.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <obs.hpp>

#include <chrono>
#include <filesystem>
#include <optional>

using namespace std::chrono_literals;
using tapeloop::AirAudioMode;
using tapeloop::AirPhase;
using tapeloop::AirSilence;
using tapeloop::BufferSettings;
using tapeloop::kMinReplayVolumeDb;
using tapeloop::obs::AirAudio;
using tapeloop::obs::CaptureManager;
using tapeloop::obs::kAirChannel;
using tapeloop::obs::kReplayAudioSupported;
using tapeloop::obs::ProgramMuter;
using tapeloop::obs::putOnAirWithAudio;
using tapeloop::obs::SequencePlayer;
using tapeloop::obs::toggleAirAudio;
using tapeloop::test::captureOf;
using tapeloop::test::IdleHost;
using tapeloop::test::makeGops;
using tapeloop::test::ObsFixture;
using tapeloop::test::OnChannel;
using tapeloop::test::silence;
using tapeloop::test::sourceOf;
using tapeloop::test::UiTasks;
using tapeloop::test::waitFor;

namespace {

// Has audio for every replay.
class EveryReplayHasAudio final : public AirAudio {
public:
	AirSilence missing(bool /*inReplay*/) const noexcept override { return AirSilence::None; }
	void play() noexcept override { ++played; }

	int played = 0;
};

// Two replays on disk, the older one picked and read, and a sound in the program.
struct StoredSetup {
	StoredSetup()
	{
		tapeloop::obs::registerReplaySource({});
		const std::filesystem::path broadcast =
			tapeloop::pathFromUtf8(host.recordingFolder()) / "Tapeloop" / "views 2026-10-09 21-00";
		tapeloop::ReplayWriter writer;
		writer.write(captureOf(broadcast, {sourceOf("a", makeGops(120))}, "newer"));
		tapeloop::ReplayCapture older = captureOf(broadcast, {sourceOf("a", makeGops(120))}, "older");
		older.capturedAtUtc -= 1'000'000'000;
		writer.write(older);
		manager.loadLibrary();
		manager.finishWrites();
		sequence.emplace(manager.library(), manager.store());
		sequence->setMuter(&muter);
		REQUIRE(manager.library().list().size() == 2);
		REQUIRE(manager.pickReplay(manager.library().list().back()));
		sequence->cueCurrent();
		REQUIRE(waitFor(
			[&] {
				UiTasks::run();
				return sequence->cuedReplay() == manager.library().current();
			},
			10s));
	}

	~StoredSetup()
	{
		sequence.reset();
		obs_wait_for_destroy_queue();
	}

	StoredSetup(const StoredSetup &) = delete;
	StoredSetup &operator=(const StoredSetup &) = delete;
	StoredSetup(StoredSetup &&) = delete;
	StoredSetup &operator=(StoredSetup &&) = delete;

	const UiTasks ui;
	IdleHost host;
	const OBSSourceAutoRelease desktop = silence("Desktop");
	const OnChannel channel{3, desktop};
	ProgramMuter muter{kAirChannel, [] {
			   }};
	CaptureManager manager{host};
	std::optional<SequencePlayer> sequence;
};

} // namespace

TEST_CASE_METHOD(ObsFixture, "a replay put on air with its audio mutes the program as the settings say",
		 "[obs][air][mute]")
{
	StoredSetup setup;
	const bool mutes = GENERATE(true, false);
	BufferSettings settings = setup.manager.settings();
	settings.airAudioMode = mutes ? AirAudioMode::MuteProgram : AirAudioMode::PlayOver;
	setup.manager.setSettings(settings);
	EveryReplayHasAudio audio;

	REQUIRE(putOnAirWithAudio(setup.manager, *setup.sequence, audio));
	CHECK(setup.sequence->state().phase() == AirPhase::Source);
	CHECK(setup.sequence->replayPlaying() == setup.manager.library().list().back());
	CHECK(audio.played == 1);
	CHECK(obs_source_muted(setup.desktop) == mutes);
}

TEST_CASE_METHOD(ObsFixture, "the audio turned on for a replay on air mutes the program as the settings say",
		 "[obs][air][mute]")
{
	StoredSetup setup;
	const bool mutes = GENERATE(true, false);
	BufferSettings settings = setup.manager.settings();
	settings.airAudioMode = mutes ? AirAudioMode::MuteProgram : AirAudioMode::PlayOver;
	setup.manager.setSettings(settings);
	EveryReplayHasAudio audio;

	REQUIRE(setup.sequence->putOnAir(setup.manager.library().current()));
	toggleAirAudio(setup.manager, *setup.sequence, audio);
	CHECK(setup.sequence->airAudioOn());
	CHECK(audio.played == 1);
	CHECK(obs_source_muted(setup.desktop) == mutes);

	toggleAirAudio(setup.manager, *setup.sequence, audio);
	CHECK_FALSE(setup.sequence->airAudioOn());
	CHECK(audio.played == 1);
	CHECK_FALSE(obs_source_muted(setup.desktop));
}

TEST_CASE_METHOD(ObsFixture, "the program is not muted for a replay that has no audio", "[obs][air][mute]")
{
	const bool turnedOff = GENERATE(false, true);
	CAPTURE(turnedOff);
	StoredSetup setup;
	BufferSettings settings = setup.manager.settings();
	REQUIRE(settings.airAudioMode == AirAudioMode::MuteProgram);
	AirSilence silence = AirSilence::NoAudioSource;
	SECTION("with no source chosen for it") {}
	SECTION("with a source chosen for it")
	{
		settings.replayAudio.uuid = obs_source_get_uuid(setup.desktop);
		silence = AirSilence::NotInReplay;
	}
	// What is missing is told before what is only turned off.
	if (turnedOff) {
		settings.replayVolumeDb = kMinReplayVolumeDb;
		settings.replayTracks = 0;
	}
	setup.manager.setSettings(settings);
	setup.sequence->chooseAirAudio(AirAudioMode::MuteProgram);

	if (GENERATE(true, false)) {
		REQUIRE(putOnAirWithAudio(setup.manager, *setup.sequence));
	} else {
		REQUIRE(setup.sequence->putOnAir(setup.manager.library().current()));
		toggleAirAudio(setup.manager, *setup.sequence);
	}
	CHECK_FALSE(setup.sequence->airAudioOn());
	CHECK(setup.sequence->state().phase() == AirPhase::Source);
	CHECK(setup.sequence->airSilence() == (kReplayAudioSupported ? silence : AirSilence::Unsupported));
	setup.muter.poll();
	CHECK_FALSE(obs_source_muted(setup.desktop));
}
