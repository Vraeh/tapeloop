// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

#include "../core/TempDirectory.hpp"

#include "core/BufferSettings.hpp"
#include "core/FileIo.hpp"
#include "obs/CaptureManager.hpp"
#include "obs/SettingsData.hpp"

#include <obs.hpp>

#include <chrono>
#include <cstdint>
#include <initializer_list>
#include <optional>
#include <string>

namespace tapeloop::test {

// A frontend with nothing on air.
class IdleHost : public obs::CaptureHost {
public:
	bool streamingActive() const override { return false; }
	bool recordingActive() const override { return false; }
	void requestSave() override {}
	std::string recordingFolder() const override { return utf8FromPath(dir_.path()); }
	std::string sceneCollectionName() const override { return "views"; }
	void buffersStopped() override {}
	uint64_t replayPlaying() const override { return 0; }

private:
	TempDirectory dir_;
};

// The video memory and the clock a manager is told, which the test sets.
struct ViewComputer {
	std::optional<uint64_t> room;
	Nanoseconds now = std::chrono::hours(1);
	// How many times the room was asked for.
	int looks = 0;

	obs::ViewConditions conditions()
	{
		return {.room =
				[this] {
					++looks;
					return room;
				},
			.now =
				[this] {
					return now;
				}};
	}
};

// Settings that capture these sources at their own size, up to 1440 lines.
inline BufferSettings capturing(std::initializer_list<std::string> uuids)
{
	BufferSettings settings;
	settings.resolution = {ResolutionMode::Fixed, 1440};
	for (const std::string &uuid : uuids) {
		settings.sources[uuid].selected = true;
	}
	return settings;
}

// A scene collection whose replay audio comes from this source, with buffers that only start
// by hand.
inline OBSDataAutoRelease collectionWithAudio(const std::string &uuid, const std::string &name)
{
	BufferSettings settings;
	settings.startWithOutputs = false;
	settings.replayAudio = {uuid, name};
	OBSDataAutoRelease data = obs::createSettingsData(saveSettings(settings));
	OBSDataAutoRelease collection = obs_data_create();
	obs_data_set_obj(collection, obs::kSettingsKey, data);
	return collection;
}

} // namespace tapeloop::test
