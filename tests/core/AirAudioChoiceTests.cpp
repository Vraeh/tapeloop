// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "core/AirAudioChoice.hpp"

#include <catch2/catch_test_macros.hpp>

using tapeloop::AirAudioChoice;
using tapeloop::AirAudioMode;

TEST_CASE("with nothing chosen for the next replay the setting holds")
{
	const AirAudioChoice choice;
	CHECK(choice.orElse(AirAudioMode::MuteProgram) == AirAudioMode::MuteProgram);
	CHECK(choice.orElse(AirAudioMode::PlayOver) == AirAudioMode::PlayOver);
}

TEST_CASE("what is chosen for the next replay stands until it is forgotten")
{
	AirAudioChoice choice;
	choice.choose(AirAudioMode::PlayOver);
	CHECK(choice.orElse(AirAudioMode::MuteProgram) == AirAudioMode::PlayOver);
	CHECK(choice.orElse(AirAudioMode::MuteProgram) == AirAudioMode::PlayOver);

	// As the setting is now, and it still stands if the setting changes.
	choice.choose(AirAudioMode::MuteProgram);
	CHECK(choice.orElse(AirAudioMode::MuteProgram) == AirAudioMode::MuteProgram);
	CHECK(choice.orElse(AirAudioMode::PlayOver) == AirAudioMode::MuteProgram);

	choice.forget();
	CHECK(choice.orElse(AirAudioMode::PlayOver) == AirAudioMode::PlayOver);
	CHECK(choice.orElse(AirAudioMode::MuteProgram) == AirAudioMode::MuteProgram);
}
