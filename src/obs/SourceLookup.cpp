// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "obs/SourceLookup.hpp"

#include "core/OverlayLayout.hpp"
#include "obs/ReplayView.hpp"

#include <util/platform.h>

#include <cstring>

namespace tapeloop::obs {

static_assert(kOverlayUuidLength == UUID_STR_LENGTH);

OBSSourceAutoRelease sourceByUuid(const char *uuid)
{
	if (!uuid || strnlen(uuid, UUID_STR_LENGTH + 1) != UUID_STR_LENGTH) {
		return nullptr;
	}
	return obs_get_source_by_uuid(uuid);
}

bool showable(obs_source_t *source)
{
	if (!source || obs_source_removed(source) || obs_obj_is_private(source) || obs_source_is_group(source)) {
		return false;
	}
	// A replay view as an overlay would draw the replay a second time, inside its box.
	const char *id = obs_source_get_unversioned_id(source);
	if (id && std::strcmp(id, kReplayViewId) == 0) {
		return false;
	}
	const obs_source_type type = obs_source_get_type(source);
	return (type == OBS_SOURCE_TYPE_INPUT || type == OBS_SOURCE_TYPE_SCENE) &&
	       (obs_source_get_output_flags(source) & OBS_SOURCE_VIDEO) != 0;
}

} // namespace tapeloop::obs
