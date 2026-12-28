// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "obs/MonitoredCapture.hpp"

#include <string_view>
#include <utility>

namespace tapeloop::obs {
namespace {

constexpr const char *kChanged = "deduplication_changed";

struct Search {
	std::string_view device;
	OBSSourceAutoRelease found;
};

bool isOnDevice(void *param, obs_source_t *source) noexcept
{
	auto &search = *static_cast<Search *>(param);
	if ((obs_source_get_output_flags(source) & OBS_SOURCE_DO_NOT_SELF_MONITOR) == 0 || obs_source_removed(source)) {
		return true;
	}
	const OBSDataAutoRelease settings = obs_source_get_settings(source);
	if (search.device != obs_data_get_string(settings, "device_id")) {
		return true;
	}
	search.found = obs_source_get_ref(source);
	return false;
}

} // namespace

MonitoredCapture::MonitoredCapture() noexcept
{
	signal_handler_connect(obs_get_signal_handler(), kChanged, handleChange, this);
}

MonitoredCapture::~MonitoredCapture()
{
	signal_handler_disconnect(obs_get_signal_handler(), kChanged, handleChange, this);
}

OBSSourceAutoRelease MonitoredCapture::find(const char *monitoringDevice) const noexcept
{
	OBSSourceAutoRelease told;
	{
		const std::lock_guard lock(mutex_);
		told = obs_weak_source_get_source(told_);
	}
	if (told && !obs_source_removed(told)) {
		return told;
	}
	if (!monitoringDevice) {
		return nullptr;
	}
	Search search{monitoringDevice, nullptr};
	obs_enum_sources(isOnDevice, &search);
	return std::move(search.found);
}

void MonitoredCapture::handleChange(void *data, calldata_t *call) noexcept
{
	auto *capture = static_cast<MonitoredCapture *>(data);
	auto *source = static_cast<obs_source_t *>(calldata_ptr(call, "source"));
	OBSWeakSourceAutoRelease told = obs_source_get_weak_source(source);
	const std::lock_guard lock(capture->mutex_);
	capture->told_ = std::move(told);
}

} // namespace tapeloop::obs
