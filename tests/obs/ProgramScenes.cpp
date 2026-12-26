// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "ProgramScenes.hpp"

#include "TestPattern.hpp"

#include <catch2/catch_test_macros.hpp>

namespace tapeloop::test {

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

OBSSourceAutoRelease silence(const char *name)
{
	OBSSourceAutoRelease source = obs_source_create(kSilenceId, name, nullptr, nullptr);
	REQUIRE(source);
	return source;
}

} // namespace tapeloop::test
