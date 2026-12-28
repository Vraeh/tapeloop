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

struct FoundCanvases {
	std::vector<OBSCanvasAutoRelease> canvases;
	bool outOfMemory = false;
};

// libobs calls this with the lock of its list of canvases held, so it only takes the
// reference.
bool addCanvas(void *param, obs_canvas_t *canvas) noexcept
{
	FoundCanvases &found = *static_cast<FoundCanvases *>(param);
	// OBS mixes a canvas along with its picture, so one without video is not heard either.
	if ((obs_canvas_get_flags(canvas) & MIX_AUDIO) == 0 || !obs_canvas_has_video(canvas)) {
		return true;
	}
	OBSCanvasAutoRelease reference = obs_canvas_get_ref(canvas);
	if (!reference) {
		return true;
	}
	try {
		found.canvases.push_back(std::move(reference));
	} catch (...) {
		found.outOfMemory = true;
	}
	return !found.outOfMemory;
}

} // namespace

std::vector<OBSCanvasAutoRelease> programCanvases()
{
	FoundCanvases found;
	obs_enum_canvases(addCanvas, &found);
	if (found.outOfMemory) {
		throw std::bad_alloc();
	}
	return std::move(found.canvases);
}

bool isMainCanvas(const obs_canvas_t *canvas) noexcept
{
	return (obs_canvas_get_flags(canvas) & MAIN) != 0;
}

// By where a source is and not by whether it is active, since a capture can hold one active
// that is nowhere in the program, or that is on a canvas which mixes only what others make
// active.
std::vector<OBSSourceAutoRelease> programSources(uint32_t airChannel)
{
	Found found;
	for (const OBSCanvasAutoRelease &canvas : programCanvases()) {
		const bool main = isMainCanvas(canvas);
		for (uint32_t channel = 0; channel < MAX_CHANNELS; ++channel) {
			if (main && channel == airChannel) {
				continue;
			}
			OBSSourceAutoRelease shown = obs_canvas_get_channel(canvas, channel);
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
	const char *kind = obs_source_get_id(source);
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
		.kind = kind ? kind : "",
		.copyOf = {},
	};
}

} // namespace tapeloop::obs
