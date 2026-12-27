// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

#include <obs.h>

#include <cstdint>
#include <string>

namespace tapeloop::obs {

// A video source that draws another one at less than full opacity: it renders its
// target into a texture and draws that with its colour and alpha scaled together, so
// a translucent overlay blends over the replay the way OBS blends any source. The
// source has its target's size; the texture is only as large as the target is shown,
// where the picture is the same that way, and never larger than the target. It has no
// audio. Tapeloop creates its sources itself, as private ones, and the type is kept out
// of OBS's list of sources to add. A public one, which only a scene collection can name,
// shows nothing. Registered once, at module load.
inline constexpr const char *kOverlayOpacityId = "tapeloop_overlay_opacity";

// The type draws with the effect in the file at effectPath.
void registerOverlayOpacity(std::string effectPath);

// A private source of kOverlayOpacityId showing target at opacity percent. It holds the
// target until it is destroyed. Null when libobs refuses, when the effect does not load
// and for a target no composition shows.
obs_source_t *createOverlayOpacity(obs_source_t *target, int32_t opacity);

// Draws a source of kOverlayOpacityId at another opacity from its next draw; any other
// source stays as it is. Takes no lock, so it can be called with a scene's held.
void setOverlayOpacity(obs_source_t *source, int32_t opacity) noexcept;

// The source a source of kOverlayOpacityId shows, valid while that source is; any other
// source is its own.
obs_source_t *overlayTarget(obs_source_t *source);

// The video memory that the textures of every source of kOverlayOpacityId take, by their
// sizes and formats. From any thread, without waiting for the graphics.
uint64_t overlayTextureBytes() noexcept;

} // namespace tapeloop::obs
