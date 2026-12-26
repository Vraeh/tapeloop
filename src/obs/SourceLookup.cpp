// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "obs/SourceLookup.hpp"

#include <util/platform.h>

namespace tapeloop::obs {

// libobs reads a whole UUID's length from the key it is given, whatever the key's own
// length, and gives sources UUIDs of that length only. Saved settings can hold any
// string, so a key of another length is a source not found.
OBSSourceAutoRelease sourceByUuid(const std::string &uuid)
{
	if (uuid.size() != UUID_STR_LENGTH) {
		return nullptr;
	}
	return obs_get_source_by_uuid(uuid.c_str());
}

} // namespace tapeloop::obs
