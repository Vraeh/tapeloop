// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

#include "obs/AirEvents.hpp"

#include <obs-frontend-api.h>

#include <optional>

namespace tapeloop::obs {

// What an event of the frontend is to a replay on air, or nothing. Apart from the frontend
// bridge, and in a header only, because the libobs tests do not link obs-frontend-api.
inline std::optional<AirEvent> airEventFor(obs_frontend_event event) noexcept
{
	switch (event) {
	case OBS_FRONTEND_EVENT_TRANSITION_STOPPED:
		return AirEvent::ProgramTransitionStopped;
	case OBS_FRONTEND_EVENT_SCENE_CHANGED:
	case OBS_FRONTEND_EVENT_STUDIO_MODE_ENABLED:
	case OBS_FRONTEND_EVENT_STUDIO_MODE_DISABLED:
		return AirEvent::ProgramChanged;
	case OBS_FRONTEND_EVENT_SCENE_COLLECTION_CHANGING:
		return AirEvent::CollectionChanging;
	case OBS_FRONTEND_EVENT_SCRIPTING_SHUTDOWN:
		return AirEvent::ScriptingShutdown;
	case OBS_FRONTEND_EVENT_SCENE_COLLECTION_CLEANUP:
		return AirEvent::CollectionCleanup;
	case OBS_FRONTEND_EVENT_SCENE_COLLECTION_CHANGED:
		return AirEvent::CollectionChanged;
	case OBS_FRONTEND_EVENT_EXIT:
		return AirEvent::Exit;
	default:
		return std::nullopt;
	}
}

} // namespace tapeloop::obs
