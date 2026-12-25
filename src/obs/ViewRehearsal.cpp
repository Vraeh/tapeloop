// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "obs/ViewRehearsal.hpp"

#include <obs.h>

#include <array>
#include <cstddef>
#include <cstdint>

namespace tapeloop::obs {
namespace {

// NUM_TEXTURES and NUM_ENCODE_TEXTURES of libobs, which are in no public header.
constexpr size_t kReadbacks = 2;
constexpr size_t kEncoderQueue = 10;

// The textures of one view. They are created and destroyed inside the graphics context.
class ViewTextures {
public:
	ViewTextures() = default;
	~ViewTextures()
	{
		for (gs_texture_t *texture : textures_) {
			gs_texture_destroy(texture);
		}
		for (gs_stagesurf_t *surface : surfaces_) {
			gs_stagesurface_destroy(surface);
		}
	}

	ViewTextures(const ViewTextures &) = delete;
	ViewTextures &operator=(const ViewTextures &) = delete;
	ViewTextures(ViewTextures &&) = delete;
	ViewTextures &operator=(ViewTextures &&) = delete;

	// In the order of obs_init_video_mix, for NV12 converted on the GPU, and then of
	// init_gpu_encoding.
	bool create(const ViewPlan &view) noexcept
	{
		const auto [width, height] = view.output;
		const bool sharable = gs_nv12_available();
		if (sharable && !addSharable(width, height)) {
			return false;
		}
		if (!addTarget(width, height, GS_R8) || !addTarget(width / 2, height / 2, GS_R8G8)) {
			return false;
		}
		for (size_t i = 0; i < kReadbacks; ++i) {
#ifdef _WIN32
			if (sharable && !add(gs_stagesurface_create_nv12(width, height))) {
				return false;
			}
#endif
			if (!add(gs_stagesurface_create(width, height, GS_R8)) ||
			    !add(gs_stagesurface_create(width / 2, height / 2, GS_R8G8))) {
				return false;
			}
		}
		if (!addTarget(view.source.width, view.source.height, GS_BGRA) || !addTarget(width, height, GS_BGRA)) {
			return false;
		}
		for (size_t i = 0; sharable && view.encoderTextures && i < kEncoderQueue; ++i) {
			if (!addSharable(width, height)) {
				return false;
			}
		}
		return true;
	}

private:
	bool addTarget(uint32_t width, uint32_t height, gs_color_format format) noexcept
	{
		return (textures_[textureCount_++] =
				gs_texture_create(width, height, format, 1, nullptr, GS_RENDER_TARGET)) != nullptr;
	}

	// The luma and the chroma of a texture that the encoder can open.
	bool addSharable(uint32_t width, uint32_t height) noexcept
	{
		gs_texture_t **luma = &textures_[textureCount_++];
		gs_texture_t **chroma = &textures_[textureCount_++];
		return gs_texture_create_nv12(luma, chroma, width, height, GS_RENDER_TARGET | GS_SHARED_KM_TEX);
	}

	bool add(gs_stagesurf_t *surface) noexcept
	{
		surfaces_[surfaceCount_++] = surface;
		return surface != nullptr;
	}

	std::array<gs_texture_t *, 2 + 2 + 2 + 2 * kEncoderQueue> textures_{};
	std::array<gs_stagesurf_t *, 3 * kReadbacks> surfaces_{};
	size_t textureCount_ = 0;
	size_t surfaceCount_ = 0;
};

} // namespace

bool rehearseView(const ViewPlan &view) noexcept
{
	obs_enter_graphics();
	bool created = false;
	{
		ViewTextures textures;
		created = textures.create(view);
	}
	// Direct3D 11 frees what was destroyed only when its commands are flushed.
	gs_flush();
	obs_leave_graphics();
	return created;
}

} // namespace tapeloop::obs
