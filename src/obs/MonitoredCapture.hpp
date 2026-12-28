// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

#include <obs.hpp>

#include <mutex>

namespace tapeloop::obs {

// The audio output capture, as OBS's Desktop Audio is one, that captures the device OBS
// monitors on. While it is active and not muted its own tracks get what OBS monitors, late and
// at its volume, whatever tracks the monitored sources are on. OBS takes those out of the
// tracks they share with it, so that they are not there twice.
class MonitoredCapture {
public:
	// Listens to OBS for as long as it exists.
	MonitoredCapture() noexcept;
	~MonitoredCapture();

	MonitoredCapture(const MonitoredCapture &) = delete;
	MonitoredCapture &operator=(const MonitoredCapture &) = delete;
	MonitoredCapture(MonitoredCapture &&) = delete;
	MonitoredCapture &operator=(MonitoredCapture &&) = delete;

	// Null for none. The one OBS last told of, which it tells through a signal that its
	// documentation does not have and that comes only when something changes. Without that,
	// one set to the same device as the monitoring by the id of both, which misses a device
	// that only one of them calls the default. It is looked for also when OBS says there is
	// none, as OBS keeps only the last one and does not go back to another still on the
	// device. UI thread.
	OBSSourceAutoRelease find(const char *monitoringDevice) const noexcept;

private:
	// OBS sends it on any thread, Windows' own for audio devices among them.
	static void handleChange(void *data, calldata_t *call) noexcept;

	mutable std::mutex mutex_;
	OBSWeakSourceAutoRelease told_;
};

} // namespace tapeloop::obs
