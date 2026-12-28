// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "ProgramScenes.hpp"

#include "TestPattern.hpp"

#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <cstddef>
#include <thread>
#include <utility>

namespace tapeloop::test {
namespace {

constexpr const char *kWatchedId = "tapeloop_test_watched";

struct Watched {
	std::function<void()> walked;
	// Whose looks count, none while the source goes on its channel and off it. libobs looks
	// on every tick of the audio, on a thread of its own.
	std::atomic<std::thread::id> thread;
};

Watched &watchedOf(obs_source_t *source)
{
	return *static_cast<Watched *>(obs_obj_get_data(source));
}

const char *watchedName(void *) noexcept
{
	return "Tapeloop test watched";
}

void *createWatched(obs_data_t *, obs_source_t *) noexcept
{
	return new Watched;
}

void destroyWatched(void *data) noexcept
{
	delete static_cast<Watched *>(data);
}

void walkWatched(void *data, obs_source_enum_proc_t, void *) noexcept
{
	const Watched &watched = *static_cast<Watched *>(data);
	if (watched.thread == std::this_thread::get_id()) {
		watched.walked();
	}
}

void renderWatched(void *, gs_effect_t *) noexcept {}

constexpr const char *kTransitionId = "tapeloop_test_transition";

const char *transitionName(void *) noexcept
{
	return "Tapeloop test transition";
}

void *createTransition(obs_data_t *, obs_source_t *source) noexcept
{
	return source;
}

void destroyTransition(void *) noexcept {}

void renderTransition(void *data, gs_effect_t *) noexcept
{
	obs_transition_video_render(static_cast<obs_source_t *>(data), nullptr);
}

bool renderTransitionAudio(void *, uint64_t *, obs_source_audio_mix *, uint32_t, size_t, size_t) noexcept
{
	return false;
}

const char *fadeName(void *) noexcept
{
	return "Tapeloop test fade";
}

void *createFade(obs_data_t *, obs_source_t *source) noexcept
{
	return source;
}

void destroyFade(void *) noexcept {}

void renderFade(void *data, gs_effect_t *) noexcept
{
	obs_transition_video_render(static_cast<obs_source_t *>(data), nullptr);
}

float fadeFrom(void *, float t) noexcept
{
	return 1.0f - t;
}

float fadeTo(void *, float t) noexcept
{
	return t;
}

bool renderFadeAudio(void *data, uint64_t *time, obs_source_audio_mix *audio, uint32_t mixers, size_t channels,
		     size_t sampleRate) noexcept
{
	return obs_transition_audio_render(static_cast<obs_source_t *>(data), time, audio, mixers, channels, sampleRate,
					   fadeFrom, fadeTo);
}

} // namespace

Scene::Scene(const char *name) : scene_(obs_scene_create(name))
{
	REQUIRE(scene_);
}

Scene::~Scene()
{
	obs_source_remove(source());
}

void Scene::addInGroup(const char *group, obs_source_t *source) const
{
	obs_sceneitem_group_add_item(obs_scene_add_group(scene_, group), add(source));
}

OnChannel::OnChannel(uint32_t channel, obs_source_t *source) : channel_(channel)
{
	obs_set_output_source(channel_, source);
}

OnChannel::~OnChannel()
{
	obs_set_output_source(channel_, nullptr);
}

Canvas::Canvas(const char *name, uint32_t flags, bool video)
{
	obs_video_info info = {};
	REQUIRE(obs_get_video_info(&info));
	canvas_ = obs_canvas_create(name, video ? &info : nullptr, flags);
	REQUIRE(canvas_);
	REQUIRE(obs_canvas_has_video(canvas_) == video);
}

void Canvas::remove()
{
	obs_canvas_remove(canvas_);
	canvas_ = nullptr;
}

WalkWatch::WalkWatch(uint32_t channel, std::function<void()> walked) : channel_(channel)
{
	obs_source_info info = {};
	info.id = kWatchedId;
	info.type = OBS_SOURCE_TYPE_INPUT;
	info.output_flags = OBS_SOURCE_VIDEO;
	info.get_name = watchedName;
	info.create = createWatched;
	info.destroy = destroyWatched;
	info.get_width = [](void *) {
		return 1U;
	};
	info.get_height = info.get_width;
	info.video_render = renderWatched;
	info.enum_active_sources = walkWatched;
	obs_register_source(&info);

	source_ = obs_source_create_private(kWatchedId, "Watched", nullptr);
	REQUIRE(source_);
	Watched &watched = watchedOf(source_);
	watched.walked = std::move(walked);
	obs_set_output_source(channel_, source_);
	watched.thread = std::this_thread::get_id();
}

WalkWatch::~WalkWatch()
{
	watchedOf(source_).thread = std::thread::id();
	obs_set_output_source(channel_, nullptr);
}

OBSSourceAutoRelease silence(const char *name)
{
	OBSSourceAutoRelease source = obs_source_create(kSilenceId, name, nullptr, nullptr);
	REQUIRE(source);
	return source;
}

OBSSourceAutoRelease plainTransition(const char *name)
{
	obs_source_info info = {};
	info.id = kTransitionId;
	info.type = OBS_SOURCE_TYPE_TRANSITION;
	info.get_name = transitionName;
	info.create = createTransition;
	info.destroy = destroyTransition;
	info.video_render = renderTransition;
	info.audio_render = renderTransitionAudio;
	obs_register_source(&info);

	OBSSourceAutoRelease transition = obs_source_create_private(kTransitionId, name, nullptr);
	REQUIRE(transition);
	return transition;
}

void registerFade()
{
	obs_source_info info = {};
	info.id = "fade_transition";
	info.type = OBS_SOURCE_TYPE_TRANSITION;
	info.get_name = fadeName;
	info.create = createFade;
	info.destroy = destroyFade;
	info.video_render = renderFade;
	info.audio_render = renderFadeAudio;
	obs_register_source(&info);
}

} // namespace tapeloop::test
