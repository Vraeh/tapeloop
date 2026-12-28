// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "obs/FrontendEvents.hpp"

#include <catch2/catch_test_macros.hpp>

#include <map>
#include <optional>

using tapeloop::obs::AirEvent;
using tapeloop::obs::airEventFor;

TEST_CASE("a replay on air answers these events of the frontend and no other", "[obs][air]")
{
	const std::map<int, AirEvent> answered{
		{OBS_FRONTEND_EVENT_TRANSITION_STOPPED, AirEvent::ProgramTransitionStopped},
		{OBS_FRONTEND_EVENT_SCENE_CHANGED, AirEvent::ProgramChanged},
		{OBS_FRONTEND_EVENT_STUDIO_MODE_ENABLED, AirEvent::ProgramChanged},
		{OBS_FRONTEND_EVENT_STUDIO_MODE_DISABLED, AirEvent::ProgramChanged},
		{OBS_FRONTEND_EVENT_SCENE_COLLECTION_CHANGING, AirEvent::CollectionChanging},
		{OBS_FRONTEND_EVENT_SCRIPTING_SHUTDOWN, AirEvent::ScriptingShutdown},
		{OBS_FRONTEND_EVENT_SCENE_COLLECTION_CLEANUP, AirEvent::CollectionCleanup},
		{OBS_FRONTEND_EVENT_SCENE_COLLECTION_CHANGED, AirEvent::CollectionChanged},
		{OBS_FRONTEND_EVENT_EXIT, AirEvent::Exit},
	};
	// The first and the last event of OBS 32.0.
	for (int event = OBS_FRONTEND_EVENT_STREAMING_STARTING; event <= OBS_FRONTEND_EVENT_CANVAS_REMOVED; ++event) {
		CAPTURE(event);
		const auto found = answered.find(event);
		const auto expected = found == answered.end() ? std::nullopt : std::optional(found->second);
		CHECK(airEventFor(static_cast<obs_frontend_event>(event)) == expected);
	}
}
