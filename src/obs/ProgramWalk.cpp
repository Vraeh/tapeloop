// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "obs/ProgramWalk.hpp"

#include <new>
#include <utility>

namespace tapeloop::obs {
namespace {

struct Found {
	std::vector<OBSSourceAutoRelease> sources;
	bool outOfMemory = false;
};

// libobs calls this with the locks of the scene or transition above the source held, or that
// of its list of sources, so it only takes the reference.
void addSource(obs_source_t *, obs_source_t *source, void *param) noexcept
{
	Found &found = *static_cast<Found *>(param);
	OBSSourceAutoRelease reference = obs_source_get_ref(source);
	// OBS mixes a removed source no more, though it keeps its place until the next frame.
	if (!reference || obs_source_removed(source)) {
		return;
	}
	try {
		found.sources.push_back(std::move(reference));
	} catch (...) {
		found.outOfMemory = true;
	}
}

bool addToAll(void *param, obs_source_t *source) noexcept
{
	addSource(nullptr, source, param);
	return true;
}

} // namespace

std::vector<OBSSourceAutoRelease> programSources(uint32_t airChannel)
{
	Found found;
	for (uint32_t channel = 0; channel < MAX_CHANNELS; ++channel) {
		if (channel == airChannel) {
			continue;
		}
		OBSSourceAutoRelease shown = obs_get_output_source(channel);
		// Under a channel whose source was removed OBS mixes nothing at all.
		if (!shown || obs_source_removed(shown)) {
			continue;
		}
		obs_source_enum_active_tree(shown, addSource, &found);
		if (found.outOfMemory) {
			throw std::bad_alloc();
		}
		found.sources.push_back(std::move(shown));
	}
	return std::move(found.sources);
}

std::vector<OBSSourceAutoRelease> allSources()
{
	Found found;
	obs_enum_all_sources(addToAll, &found);
	if (found.outOfMemory) {
		throw std::bad_alloc();
	}
	return std::move(found.sources);
}

WalkedSource walkedSource(obs_source_t *source)
{
	const char *name = obs_source_get_name(source);
	const uint32_t flags = obs_source_get_output_flags(source);
	return {
		.uuid = obs_source_get_uuid(source),
		.name = name ? name : "",
		.isPrivate = obs_obj_is_private(source),
		.input = obs_source_get_type(source) == OBS_SOURCE_TYPE_INPUT,
		.audio = (flags & OBS_SOURCE_AUDIO) != 0,
		.composite = (flags & OBS_SOURCE_COMPOSITE) != 0,
		.mixers = obs_source_get_audio_mixers(source),
		.monitorOnly = obs_source_get_monitoring_type(source) == OBS_MONITORING_TYPE_MONITOR_ONLY,
		.muted = obs_source_muted(source),
	};
}

} // namespace tapeloop::obs
