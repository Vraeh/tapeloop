// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

#include <obs.hpp>

#include <cstdint>
#include <functional>

namespace tapeloop::test {

// A scene of the user's, which OBS keeps until it is removed.
class Scene {
public:
	explicit Scene(const char *name);
	~Scene();

	Scene(const Scene &) = delete;
	Scene &operator=(const Scene &) = delete;
	Scene(Scene &&) = delete;
	Scene &operator=(Scene &&) = delete;

	obs_source_t *source() const { return obs_scene_get_source(scene_); }
	obs_sceneitem_t *add(obs_source_t *source) const { return obs_scene_add(scene_, source); }

	// Puts the source in a group of the scene.
	void addInGroup(const char *group, obs_source_t *source) const;

private:
	OBSSceneAutoRelease scene_;
};

// Shows a source on an output channel of OBS.
class OnChannel {
public:
	OnChannel(uint32_t channel, obs_source_t *source);
	~OnChannel();

	OnChannel(const OnChannel &) = delete;
	OnChannel &operator=(const OnChannel &) = delete;
	OnChannel(OnChannel &&) = delete;
	OnChannel &operator=(OnChannel &&) = delete;

private:
	uint32_t channel_;
};

// A canvas beside OBS's main one, as a plugin makes for a vertical video.
class Canvas {
public:
	explicit Canvas(const char *name, uint32_t flags = PROGRAM, bool video = true);
	~Canvas() = default;

	Canvas(const Canvas &) = delete;
	Canvas &operator=(const Canvas &) = delete;
	Canvas(Canvas &&) = delete;
	Canvas &operator=(Canvas &&) = delete;

	obs_canvas_t *get() const { return canvas_; }
	void show(uint32_t channel, obs_source_t *source) const { obs_canvas_set_channel(canvas_, channel, source); }

	// It is there for as long as someone else holds it.
	void remove();

private:
	OBSCanvasAutoRelease canvas_;
};

// Puts a source on the channel that calls back each time this thread looks at what is live
// there.
class WalkWatch {
public:
	WalkWatch(uint32_t channel, std::function<void()> walked);
	~WalkWatch();

	WalkWatch(const WalkWatch &) = delete;
	WalkWatch &operator=(const WalkWatch &) = delete;
	WalkWatch(WalkWatch &&) = delete;
	WalkWatch &operator=(WalkWatch &&) = delete;

private:
	uint32_t channel_;
	OBSSourceAutoRelease source_;
};

// An input with audio only and no samples.
OBSSourceAutoRelease silence(const char *name);

// A transition without sound, in place of OBS's, which the harness does not load.
OBSSourceAutoRelease plainTransition(const char *name);

// Stands in for OBS's fade, which the harness does not load: it draws nothing while it
// runs and stops once its time is up, as OBS's own transitions do.
void registerFade();

} // namespace tapeloop::test
