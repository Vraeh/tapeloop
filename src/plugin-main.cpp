// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#ifdef TAPELOOP_FFMPEG
#include "decode/FFmpegDecoder.hpp"
#include "decode/FFmpegVersion.hpp"
#endif
#include "obs/CaptureOutput.hpp"
#include "obs/FrontendBridge.hpp"
#include "obs/ManagerDockBackend.hpp"
#include "obs/OverlayOpacity.hpp"
#include "obs/PreviewDisplay.hpp"
#include "obs/RenderAdapter.hpp"
#include "obs/ReplaySource.hpp"
#include "obs/ReplayView.hpp"
#include "ui/TapeloopDock.hpp"

#include <obs-frontend-api.h>
#include <obs-module.h>
#include <plugin-support.h>

#include <cstdint>
#include <memory>
#include <optional>
#include <string>

OBS_DECLARE_MODULE()
OBS_MODULE_USE_DEFAULT_LOCALE(PLUGIN_NAME, "en-US")

namespace {

constexpr const char *kDockId = "tapeloop";

std::unique_ptr<tapeloop::obs::FrontendBridge> bridge;
std::unique_ptr<tapeloop::obs::ManagerDockBackend> dockBackend;
tapeloop::obs::PreviewDisplayFactory previews;

void addDock()
{
	dockBackend = std::make_unique<tapeloop::obs::ManagerDockBackend>(bridge->manager(), &bridge->sequence(),
									  &bridge->sceneCatalog(),
									  &bridge->propertiesOpener(), &previews);
	auto *dock = new tapeloop::ui::TapeloopDock(
		*dockBackend, [](const char *key) { return QString::fromUtf8(obs_module_text(key)); },
		static_cast<QWidget *>(obs_frontend_get_main_window()));
	// OBS owns the dock once it is added, and deletes it with the main window.
	if (!obs_frontend_add_dock_by_id(kDockId, obs_module_text("Dock.Title"), dock)) {
		delete dock;
	}
}

// Without FFmpeg there is no decoder yet, and the replay sources draw nothing. Decoders
// whose pictures may stay on the GPU decode on the adapter OBS renders with; OBS made its
// graphics before it loads modules, and keeps them while it runs.
tapeloop::obs::ReplayPlayer::DecoderFactory replayDecoders()
{
#ifdef TAPELOOP_FFMPEG
	std::optional<uint64_t> adapter;
#ifdef _WIN32
	obs_enter_graphics();
	adapter = tapeloop::obs::renderAdapterLuid();
	obs_leave_graphics();
#endif
	return [adapter](bool onGpu) {
		tapeloop::decode::FFmpegDecoderConfig config;
		if (onGpu) {
			config.adapterLuid = adapter;
		}
		return std::make_unique<tapeloop::decode::FFmpegDecoder>(config);
	};
#else
	return {};
#endif
}

std::string overlayOpacityEffect()
{
	const std::unique_ptr<char, decltype(&bfree)> path(obs_module_file("effects/opacity.effect"), bfree);
	if (!path) {
		obs_log(LOG_ERROR, "effects/opacity.effect is missing, so overlays are drawn at full opacity");
		return {};
	}
	return path.get();
}

} // namespace

const char *obs_module_name()
{
	return "Tapeloop";
}

const char *obs_module_description()
{
	return obs_module_text("Description");
}

bool obs_module_load()
{
	try {
		// The types come first, since the bridge creates its replay source as it is built.
		// OBS cannot take a type back: they stay registered when the rest fails, and
		// nothing creates one then.
		tapeloop::obs::registerCaptureOutput();
		tapeloop::obs::registerReplaySource(replayDecoders());
		tapeloop::obs::registerReplayView(obs_module_text("ReplayView.Name"));
		tapeloop::obs::registerOverlayOpacity(overlayOpacityEffect());
		bridge = std::make_unique<tapeloop::obs::FrontendBridge>();
		addDock();
	} catch (...) {
		// OBS does not unload a module whose load failed.
		dockBackend.reset();
		bridge.reset();
		obs_log(LOG_ERROR, "could not start");
		return false;
	}
	obs_log(LOG_INFO, "plugin loaded successfully (version %s)", PLUGIN_VERSION);
#ifdef TAPELOOP_FFMPEG
	obs_log(LOG_INFO, "decoding with FFmpeg %s", tapeloop::decode::ffmpegVersion());
#endif
	return true;
}

void obs_module_unload()
{
	// The dock went with the main window, and the frontend API with it.
	try {
		dockBackend.reset();
		bridge.reset();
	} catch (...) {
		obs_log(LOG_ERROR, "could not stop cleanly");
	}
	obs_log(LOG_INFO, "plugin unloaded");
}
