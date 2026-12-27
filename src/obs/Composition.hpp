// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

#include "core/OverlayLayout.hpp"

#include <obs.h>

#include <memory>
#include <string>
#include <vector>

namespace tapeloop::obs {

// The base size of OBS's main canvas, or the default size when OBS has no video.
CanvasSize mainCanvas();

// What a replay goes on air as: a private scene, never in OBS's scene list, holding the
// replay fitted to the canvas and, above it, the visible overlays in their order. The
// overlays are values made at some canvas; they are placed at the main canvas when
// applied. The UI thread only, but for the signal of a removed source and what it queues.
class Composition {
public:
	// Shows this source, which outlives the composition, as the replay. Without one there
	// is no scene.
	explicit Composition(obs_source_t *replay);
	~Composition();

	Composition(const Composition &) = delete;
	Composition &operator=(const Composition &) = delete;
	Composition(Composition &&) = delete;
	Composition &operator=(Composition &&) = delete;

	// The scene, or null when there is none.
	obs_source_t *source() const noexcept;
	const OverlaySettings &overlays() const noexcept { return overlays_; }
	// Shown from the next apply().
	void setOverlays(const OverlaySettings &overlays);
	// Adds, removes and reorders scene items when the overlays, the canvas or which of
	// their sources can be shown changed since it last did, and otherwise only places the
	// overlays again. An overlay that stays keeps its item, so an edit of another one does
	// not hide and show its source.
	void apply();
	// Empties the scene and lets go of it, for good.
	void destroy();

private:
	static void handleSourceRemove(void *data, calldata_t *call) noexcept;
	// Logs each overlay that is left out once, until its source is found again or it is in
	// the overlays no more. `found` has a value for each visible one.
	void logMissing(const std::vector<OverlayItem> &items, const std::vector<bool> &found);

	obs_scene_t *scene_ = nullptr;
	// Owned by the scene.
	obs_sceneitem_t *replayItem_ = nullptr;
	OverlaySettings overlays_;
	bool stale_ = true;
	CanvasSize placedAt_{0, 0};
	// Whether each visible overlay's source could be shown when the scene was last built.
	std::vector<bool> found_;
	// The UUIDs, or names without one, of the overlays logged as left out.
	std::vector<std::string> missing_;
};

} // namespace tapeloop::obs
