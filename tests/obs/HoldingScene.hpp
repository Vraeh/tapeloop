// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

#include <obs.hpp>

#include <initializer_list>

namespace tapeloop::test {

// A scene of the user's with the sources it is given, as every source of a collection is in
// one. It is not on the program. The main canvas keeps it until it is removed, which it is
// when it goes, if the test has not removed it before.
class HoldingScene {
public:
	explicit HoldingScene(std::initializer_list<obs_source_t *> sources, const char *name = "Holding")
		: scene_(obs_scene_create(name))
	{
		for (obs_source_t *source : sources) {
			add(source);
		}
	}
	~HoldingScene() { obs_source_remove(source()); }

	HoldingScene(const HoldingScene &) = delete;
	HoldingScene &operator=(const HoldingScene &) = delete;
	HoldingScene(HoldingScene &&) = delete;
	HoldingScene &operator=(HoldingScene &&) = delete;

	obs_scene_t *scene() const { return scene_; }
	obs_source_t *source() const { return obs_scene_get_source(scene_); }

	// The scene owns the item.
	obs_sceneitem_t *add(obs_source_t *source) { return obs_scene_add(scene_, source); }
	// As OBS deletes a source from the scene: only its item goes, and the source with the
	// last of those.
	void remove(obs_source_t *source)
	{
		obs_sceneitem_remove(obs_scene_find_source(scene_, obs_source_get_name(source)));
	}

private:
	OBSSceneAutoRelease scene_;
};

} // namespace tapeloop::test
