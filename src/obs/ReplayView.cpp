// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "obs/ReplayView.hpp"

#include "obs/Composition.hpp"
#include "obs/ReplayPlayer.hpp"
#include "obs/ReplaySource.hpp"

#include <obs.hpp>

#include <algorithm>
#include <cstring>
#include <memory>
#include <mutex>
#include <unordered_set>
#include <utility>
#include <vector>

namespace tapeloop::obs {
namespace {

// The views render on the graphics thread while the UI thread sets what they show.
struct Viewed {
	std::mutex mutex;
	obs_source_t *replay = nullptr;
	ReplayPlayer *player = nullptr;
	bool onAir = false;
};

Viewed &viewed()
{
	static Viewed instance;
	return instance;
}

const char *name(void *typeData) noexcept
{
	return static_cast<const std::string *>(typeData)->c_str();
}

void *create(obs_data_t *, obs_source_t *source) noexcept
{
	// A view keeps nothing of its own; libobs only needs data that is not null.
	return obs_source_get_type_data(source);
}

void destroy(void *) noexcept {}

uint32_t width(void *) noexcept
{
	return static_cast<uint32_t>(mainCanvas().width);
}

uint32_t height(void *) noexcept
{
	return static_cast<uint32_t>(mainCanvas().height);
}

void render(void *, gs_effect_t *) noexcept
{
	Viewed &shared = viewed();
	const std::lock_guard lock(shared.mutex);
	if (!shared.player || !shared.onAir) {
		return;
	}
	const PlayerState state = shared.player->state();
	if (!state.loaded) {
		return;
	}
	if (state.width == 0 || state.height == 0) {
		// The replay has no size until a tick finds its first picture ready. One that came
		// since that tick is not to be seen before it can be fitted: clipped whole, it is
		// taken in unseen.
		const gs_rect none = {};
		gs_set_scissor_rect(&none);
		obs_source_video_render(shared.replay);
		gs_set_scissor_rect(nullptr);
		return;
	}
	const CanvasSize canvas = mainCanvas();
	const auto boxWidth = static_cast<float>(canvas.width);
	const auto boxHeight = static_cast<float>(canvas.height);
	const auto pictureWidth = static_cast<float>(state.width);
	const auto pictureHeight = static_cast<float>(state.height);
	const float scale = std::min(boxWidth / pictureWidth, boxHeight / pictureHeight);
	gs_matrix_push();
	gs_matrix_translate3f((boxWidth - pictureWidth * scale) / 2.0f, (boxHeight - pictureHeight * scale) / 2.0f,
			      0.0f);
	gs_matrix_scale3f(scale, scale, 1.0f);
	obs_source_video_render(shared.replay);
	gs_matrix_pop();
}

void freeName(void *typeData) noexcept
{
	const std::unique_ptr<std::string> displayName(static_cast<std::string *>(typeData));
}

void noteView(obs_source_t *, obs_source_t *child, void *param) noexcept
{
	if (isReplayView(child)) {
		*static_cast<bool *>(param) = true;
	}
}

struct ViewSearch {
	// Whether an item counts whatever shows of it, with its show and hide transitions.
	bool hiddenToo = false;
	bool found = false;
	// Every source met that counts, looked through in turn. Kept until the end, so that none
	// of them goes inside a scene's lock.
	std::vector<OBSSource> sources;
	std::unordered_set<obs_source_t *> met;
};

void meet(ViewSearch &search, obs_source_t *source)
{
	if (!source) {
		return;
	}
	noteView(nullptr, source, &search.found);
	if (!search.found && search.met.insert(source).second) {
		search.sources.emplace_back(source);
	}
}

bool lookAtItem(obs_scene_t *, obs_sceneitem_t *item, void *param) noexcept
{
	auto &search = *static_cast<ViewSearch *>(param);
	obs_source_t *source = obs_sceneitem_get_source(item);
	try {
		if (search.hiddenToo) {
			meet(search, source);
			meet(search, obs_sceneitem_get_transition(item, true));
			meet(search, obs_sceneitem_get_transition(item, false));
		} else if (obs_sceneitem_visible(item) && !obs_source_removed(source)) {
			// The item of a removed source stays until the scene is next rendered.
			meet(search, source);
		}
	} catch (...) {
		return false;
	}
	return !search.found;
}

// Looks once in each scene that scenes and groups lead to: obs_source_enum_full_tree goes
// through it again for each way to it, and to the end though a view was found.
bool findView(obs_source_t *root, bool hiddenToo)
{
	ViewSearch search;
	search.hiddenToo = hiddenToo;
	if (root) {
		search.sources.emplace_back(root);
	}
	for (size_t next = 0; next < search.sources.size() && !search.found; ++next) {
		obs_source_t *source = search.sources[next];
		if (obs_scene_t *inside = obs_group_or_scene_from_source(source)) {
			obs_scene_enum_items(inside, lookAtItem, &search);
		} else {
			obs_source_enum_full_tree(source, noteView, &search.found);
		}
	}
	return search.found;
}

} // namespace

bool isReplayView(obs_source_t *source)
{
	const char *id = obs_source_get_unversioned_id(source);
	return id && std::strcmp(id, kReplayViewId) == 0;
}

void registerReplayView(std::string displayName)
{
	auto typeData = std::make_unique<std::string>(std::move(displayName));
	obs_source_info info = {};
	info.id = kReplayViewId;
	info.type = OBS_SOURCE_TYPE_INPUT;
	info.output_flags = OBS_SOURCE_VIDEO | OBS_SOURCE_CUSTOM_DRAW | OBS_SOURCE_SRGB | OBS_SOURCE_DO_NOT_DUPLICATE |
			    OBS_SOURCE_CAP_DONT_SHOW_PROPERTIES;
	info.get_name = name;
	info.create = create;
	info.destroy = destroy;
	info.get_width = width;
	info.get_height = height;
	info.video_render = render;
	// libobs frees it with the type at shutdown, or at once when it refuses the type.
	info.type_data = typeData.release();
	info.free_type_data = freeName;
	obs_register_source(&info);
}

void setViewedReplay(obs_source_t *replay)
{
	ReplayPlayer *player = replayPlayer(replay);
	Viewed &shared = viewed();
	const std::lock_guard lock(shared.mutex);
	shared.replay = player ? replay : nullptr;
	shared.player = player;
	shared.onAir = false;
}

void setViewedReplayOnAir(obs_source_t *replay, bool onAir)
{
	Viewed &shared = viewed();
	// Waits for a view being drawn, so that what the caller loads next is not drawn.
	const std::lock_guard lock(shared.mutex);
	if (replay && shared.replay == replay) {
		shared.onAir = onAir;
	}
}

void unsetViewedReplay(obs_source_t *replay)
{
	Viewed &shared = viewed();
	const std::lock_guard lock(shared.mutex);
	if (replay && shared.replay == replay) {
		shared.replay = nullptr;
		shared.player = nullptr;
		shared.onAir = false;
	}
}

bool holdsReplayView(obs_source_t *scene)
{
	return findView(scene, true);
}

bool showsReplayView(obs_source_t *scene)
{
	// Not obs_source_enum_active_tree: a nested scene or group just hidden stays active until
	// the audio of the scene it is in is mixed, which it is not while off air.
	return findView(scene, false);
}

} // namespace tapeloop::obs
