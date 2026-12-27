// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

#include "decode/Picture.hpp"

#include <graphics/vec3.h>
#include <graphics/vec4.h>
#include <obs.h>

#include <array>
#include <cstdint>

namespace tapeloop::obs {

// Copies a picture in memory into textures of its own, and converts it to RGB while
// drawing. Everything here, destruction included, runs inside the graphics context, on
// whichever thread entered it: OBS's graphics thread, or a thread another plugin draws
// the replay source on.
class PictureRenderer {
public:
	PictureRenderer() = default;
	~PictureRenderer();

	PictureRenderer(const PictureRenderer &) = delete;
	PictureRenderer &operator=(const PictureRenderer &) = delete;
	PictureRenderer(PictureRenderer &&) = delete;
	PictureRenderer &operator=(PictureRenderer &&) = delete;

	// The picture can be released once this returns. A failure leaves nothing to
	// draw.
	bool upload(const decode::Picture &picture) noexcept;
	// At the origin of the current matrix. False when there is no picture.
	bool draw(uint32_t width, uint32_t height) noexcept;
	// For planes held elsewhere, such as the textures of SharedPictures. The planes
	// of colors are not read.
	bool drawNv12(gs_texture_t *luma, gs_texture_t *chroma, const decode::Picture &colors, uint32_t width,
		      uint32_t height) noexcept;
	bool hasPicture() const noexcept { return ready_; }
	// Also frees the textures.
	void clear() noexcept;

private:
	bool makeEffect() noexcept;
	bool makeTextures(const decode::Picture &picture) noexcept;
	void setColors(const decode::Picture &picture) noexcept;
	void drawPlanes(decode::PixelLayout layout, const std::array<gs_texture_t *, 3> &planes, uint32_t lumaWidth,
			uint32_t width, uint32_t height) noexcept;

	gs_effect_t *effect_ = nullptr;
	// Looked up once, when the effect is made.
	struct Params {
		gs_eparam_t *luma = nullptr;
		gs_eparam_t *chroma = nullptr;
		gs_eparam_t *chromaV = nullptr;
		std::array<gs_eparam_t *, 3> toRgb{};
		gs_eparam_t *rangeMin = nullptr;
		gs_eparam_t *rangeMax = nullptr;
		gs_eparam_t *chromaShift = nullptr;
	} params_;
	std::array<gs_texture_t *, 3> planes_{};
	decode::PixelLayout layout_ = decode::PixelLayout::I420;
	uint32_t width_ = 0;
	uint32_t height_ = 0;
	decode::Picture colors_;
	// Rows of the YUV to RGB matrix, and the range the YUV values are clamped to.
	std::array<vec4, 3> toRgb_{};
	vec3 rangeMin_{};
	vec3 rangeMax_{};
	bool ready_ = false;
};

} // namespace tapeloop::obs
