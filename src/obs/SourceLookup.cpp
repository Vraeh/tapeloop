// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "obs/SourceLookup.hpp"

#include "core/OverlayLayout.hpp"
#include "obs/ReplayView.hpp"

#include <util/platform.h>

#include <algorithm>
#include <cstring>
#include <unordered_set>
#include <utility>

namespace tapeloop::obs {
namespace {

// Leaves out one that is on its way out, which gives no reference any more.
template<typename Kept, typename Object> bool keep(void *param, Object *object) noexcept
{
	try {
		if (Kept kept(object); kept) {
			static_cast<std::vector<Kept> *>(param)->push_back(std::move(kept));
		}
	} catch (...) {
		return false;
	}
	return true;
}

struct Search {
	std::unordered_set<obs_source_t *> missing;
	// Every scene and group met, looked through in turn. Kept until the end, so that none
	// of them goes inside another one's lock.
	std::vector<OBSSource> scenes;
	std::unordered_set<obs_source_t *> met;
};

bool lookAtItem(obs_scene_t *, obs_sceneitem_t *item, void *param) noexcept
{
	auto &search = *static_cast<Search *>(param);
	obs_source_t *source = obs_sceneitem_get_source(item);
	search.missing.erase(source);
	try {
		if (obs_source_get_type(source) == OBS_SOURCE_TYPE_SCENE && search.met.insert(source).second) {
			search.scenes.emplace_back(source);
		}
	} catch (...) {
		return false;
	}
	return !search.missing.empty();
}

} // namespace

static_assert(kOverlayUuidLength == UUID_STR_LENGTH);

OBSSourceAutoRelease sourceByUuid(const char *uuid)
{
	if (!uuid || strnlen(uuid, UUID_STR_LENGTH + 1) != UUID_STR_LENGTH) {
		return nullptr;
	}
	return obs_get_source_by_uuid(uuid);
}

bool capturable(obs_source_t *source)
{
	return obs_source_get_type(source) == OBS_SOURCE_TYPE_INPUT &&
	       (obs_source_get_output_flags(source) & OBS_SOURCE_VIDEO) != 0 && !isReplayView(source);
}

bool showable(obs_source_t *source)
{
	if (!source || obs_source_removed(source) || obs_obj_is_private(source) || obs_source_is_group(source)) {
		return false;
	}
	// A replay view as an overlay would draw the replay a second time, inside its box.
	if (isReplayView(source)) {
		return false;
	}
	const obs_source_type type = obs_source_get_type(source);
	return (type == OBS_SOURCE_TYPE_INPUT || type == OBS_SOURCE_TYPE_SCENE) &&
	       (obs_source_get_output_flags(source) & OBS_SOURCE_VIDEO) != 0;
}

std::vector<bool> inUserScenes(std::span<obs_source_t *const> sources)
{
	const auto lookedFor = [](obs_source_t *source) {
		return source && !obs_source_removed(source) && !obs_obj_is_private(source);
	};
	Search search;
	for (obs_source_t *source : sources) {
		if (lookedFor(source) && !obs_scene_from_source(source)) {
			search.missing.insert(source);
		}
	}
	if (!search.missing.empty()) {
		// A plugin can give the user more canvases than OBS's own, each with its scenes.
		std::vector<OBSCanvas> canvases;
		obs_enum_canvases(keep<OBSCanvas, obs_canvas_t>, &canvases);
		std::vector<OBSSource> own;
		for (obs_canvas_t *canvas : canvases) {
			obs_canvas_enum_scenes(canvas, keep<OBSSource, obs_source_t>, &own);
		}
		// OBS lists groups with the scenes. One is reached through the scene it is in, and
		// not at all once the user has removed it.
		std::erase_if(own, [](obs_source_t *source) { return !obs_scene_from_source(source); });
		search.met.insert(own.begin(), own.end());
		search.scenes = std::move(own);
	}
	for (size_t next = 0; next < search.scenes.size() && !search.missing.empty(); ++next) {
		obs_source_t *source = search.scenes[next];
		obs_scene_t *scene = obs_group_or_scene_from_source(source);
		if (!obs_source_removed(source)) {
			obs_scene_enum_items(scene, lookAtItem, &search);
		}
	}

	std::vector<bool> found(sources.size());
	std::transform(sources.begin(), sources.end(), found.begin(),
		       [&](obs_source_t *source) { return lookedFor(source) && !search.missing.contains(source); });
	return found;
}

} // namespace tapeloop::obs
