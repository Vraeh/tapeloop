// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "obs/OverlayOpacity.hpp"

#include "obs/SourceLookup.hpp"

#include <graphics/matrix4.h>
#include <obs.hpp>
#include <util/base.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <memory>
#include <new>
#include <utility>

namespace tapeloop::obs {
namespace {

constexpr const char *kTargetKey = "target";
constexpr const char *kOpacityKey = "opacity";

std::atomic<uint64_t> &allTextureBytes() noexcept
{
	static std::atomic<uint64_t> bytes{0};
	return bytes;
}

// How the target lies in the texture along one side: at this scale, from this many pixels
// in, which a negative offset puts before its first one.
struct Side {
	uint32_t pixels = 0;
	float scale = 1.0f;
	float offset = 0.0f;
};

struct OverlayOpacity {
	obs_source_t *self = nullptr;
	// Held, and set before the source can be drawn.
	obs_source_t *target = nullptr;
	// Set by the UI thread and read by draws.
	std::atomic<float> opacity{1.0f};
	// libobs keeps an effect loaded from a file until its graphics go.
	gs_effect_t *effect = nullptr;
	gs_eparam_t *image = nullptr;
	gs_eparam_t *scale = nullptr;
	// Made again only when a draw is in another colour format or needs another size.
	gs_texrender_t *texture = nullptr;
	// As the texture was last drawn.
	Side across;
	Side down;
	// Its share of allTextureBytes.
	uint64_t textureBytes = 0;
};

float shareOf(long long percent)
{
	return static_cast<float>(std::clamp<long long>(percent, 0, 100)) / 100.0f;
}

const char *name(void *) noexcept
{
	return "Tapeloop overlay opacity";
}

void setTextureBytes(OverlayOpacity &wrapper, uint64_t bytes)
{
	allTextureBytes() += bytes - wrapper.textureBytes;
	wrapper.textureBytes = bytes;
}

void destroy(void *data) noexcept
{
	std::unique_ptr<OverlayOpacity> wrapper(static_cast<OverlayOpacity *>(data));
	obs_source_release(wrapper->target);
	obs_enter_graphics();
	gs_texrender_destroy(wrapper->texture);
	setTextureBytes(*wrapper, 0);
	obs_leave_graphics();
}

void *create(obs_data_t *settings, obs_source_t *source) noexcept
{
	const auto *effectPath = static_cast<const std::string *>(obs_source_get_type_data(source));
	// Module load has said so when the effect is missing. A public one was not made by
	// Tapeloop but named by the scene collection.
	if (!effectPath || effectPath->empty() || !obs_obj_is_private(source)) {
		return nullptr;
	}
	std::unique_ptr<OverlayOpacity> wrapper(new (std::nothrow) OverlayOpacity);
	if (!wrapper) {
		return nullptr;
	}
	wrapper->self = source;
	wrapper->opacity = shareOf(obs_data_get_int(settings, kOpacityKey));

	obs_enter_graphics();
	char *error = nullptr;
	wrapper->effect = gs_effect_create_from_file(effectPath->c_str(), &error);
	if (wrapper->effect) {
		wrapper->image = gs_effect_get_param_by_name(wrapper->effect, "image");
		wrapper->scale = gs_effect_get_param_by_name(wrapper->effect, "opacity");
	}
	wrapper->texture = gs_texrender_create(GS_RGBA, GS_ZS_NONE);
	obs_leave_graphics();
	const bool loaded = wrapper->effect && wrapper->image && wrapper->scale;
	if (!loaded) {
		blog(LOG_ERROR, "[tapeloop] The overlay opacity effect '%s' does not load: %s", effectPath->c_str(),
		     error ? error : "it is missing or lacks its parameters");
	}
	bfree(error);

	const OBSSourceAutoRelease target = sourceByUuid(obs_data_get_string(settings, kTargetKey));
	if (showable(target)) {
		wrapper->target = obs_source_get_ref(target);
	}
	if (!loaded || !wrapper->texture || !wrapper->target) {
		destroy(wrapper.release());
		return nullptr;
	}
	return wrapper.release();
}

uint32_t width(void *data) noexcept
{
	return obs_source_get_width(static_cast<OverlayOpacity *>(data)->target);
}

uint32_t height(void *data) noexcept
{
	return obs_source_get_height(static_cast<OverlayOpacity *>(data)->target);
}

void enumSources(void *data, obs_source_enum_proc_t callback, void *param) noexcept
{
	const auto &wrapper = *static_cast<OverlayOpacity *>(data);
	callback(wrapper.self, wrapper.target, param);
}

gs_color_space colorSpace(void *data, size_t count, const gs_color_space *preferred) noexcept
{
	return obs_source_get_color_space(static_cast<OverlayOpacity *>(data)->target, count, preferred);
}

void tick(void *data, float) noexcept
{
	gs_texrender_reset(static_cast<OverlayOpacity *>(data)->texture);
}

// Whether the target drawn smaller is the picture that drawing it whole and scaling that
// gives. A scene has edges of its own inside, a filter or a deinterlacer works on the
// pixels it is given, and a source that does not know of sRGB scales them in another
// space. OBS draws the frames of an asynchronous source itself.
bool scalesAsDrawn(obs_source_t *target)
{
	return obs_source_get_type(target) != OBS_SOURCE_TYPE_SCENE && obs_source_filter_count(target) == 0 &&
	       obs_source_get_deinterlace_mode(target) == OBS_DEINTERLACE_MODE_DISABLE &&
	       (obs_source_get_output_flags(target) & (OBS_SOURCE_SRGB | OBS_SOURCE_ASYNC)) != 0;
}

// The texture's side for a target of this size drawn at a scale from a position. A smaller
// one has the very pixels that the draw covers, those with their middle inside it, so that
// drawing them where they are does not scale or soften them again.
Side sideOf(uint32_t size, float scale, float position)
{
	if (scale < 1.0f) {
		// A position is rounded to 1/256 of a pixel when it is drawn, so an edge up to
		// half of that past the middle of a pixel is on it.
		constexpr float kRounding = 1.0f / 512.0f;
		const float first = std::ceil(position - 0.5f - kRounding);
		const float end = std::ceil(position + static_cast<float>(size) * scale - 0.5f - kRounding);
		const auto pixels = static_cast<uint32_t>(std::max(end - first, 0.0f));
		if (pixels < size) {
			return {pixels, scale, position - first};
		}
	}
	return {size};
}

// Draws the target into a texture of these sides, premultiplied by its alpha as OBS's
// scene items are, in the colour space this draw is in.
void drawTarget(OverlayOpacity &wrapper, const Side &across, const Side &down)
{
	const gs_color_space space = gs_get_color_space();
	const gs_color_format format = gs_get_format_from_space(space);
	if (wrapper.texture && gs_texrender_get_format(wrapper.texture) != format) {
		gs_texrender_destroy(wrapper.texture);
		wrapper.texture = nullptr;
	}
	if (!wrapper.texture) {
		wrapper.texture = gs_texrender_create(format, GS_ZS_NONE);
	}
	// Drawn once a frame, however many views show it, at the size the first one needs.
	if (gs_texrender_begin_with_color_space(wrapper.texture, across.pixels, down.pixels, space)) {
		wrapper.across = across;
		wrapper.down = down;
		gs_blend_state_push();
		gs_enable_blending(true);
		gs_blend_function_separate(GS_BLEND_SRCALPHA, GS_BLEND_INVSRCALPHA, GS_BLEND_ONE, GS_BLEND_INVSRCALPHA);
		const vec4 clear = {};
		gs_clear(GS_CLEAR_COLOR, &clear, 0.0f, 0);
		gs_ortho(0.0f, static_cast<float>(across.pixels), 0.0f, static_cast<float>(down.pixels), -100.0f,
			 100.0f);
		gs_matrix_translate3f(across.offset, down.offset, 0.0f);
		gs_matrix_scale3f(across.scale, down.scale, 1.0f);
		obs_source_video_render(wrapper.target);
		gs_blend_state_pop();
		gs_texrender_end(wrapper.texture);
	}
}

uint64_t bytesOf(gs_texture_t *texture)
{
	return uint64_t{gs_texture_get_width(texture)} * gs_texture_get_height(texture) *
	       gs_get_format_bpp(gs_texture_get_color_format(texture)) / 8;
}

void render(void *data, gs_effect_t *) noexcept
{
	auto &wrapper = *static_cast<OverlayOpacity *>(data);
	// A scene only lets go of a removed source it holds itself.
	if (obs_source_removed(wrapper.target)) {
		return;
	}
	const uint32_t cx = obs_source_get_width(wrapper.target);
	const uint32_t cy = obs_source_get_height(wrapper.target);
	Side across{cx};
	Side down{cy};
	// The scene item's transform, in pixels of the canvas. OBS draws an item that is
	// cropped, by its box too, or blended through a texture of its own and scales that, so
	// nothing is scaled here.
	matrix4 transform = {};
	gs_matrix_get(&transform);
	// NOLINTBEGIN(cppcoreguidelines-pro-type-union-access): the vectors of libobs are unions.
	const bool upright = transform.x.y == 0.0f && transform.y.x == 0.0f && transform.x.x > 0.0f &&
			     transform.y.y > 0.0f;
	if (upright && scalesAsDrawn(wrapper.target)) {
		across = sideOf(cx, transform.x.x, transform.t.x);
		down = sideOf(cy, transform.y.y, transform.t.y);
	}
	// NOLINTEND(cppcoreguidelines-pro-type-union-access)
	if (across.pixels == 0 || down.pixels == 0) {
		return;
	}
	drawTarget(wrapper, across, down);
	gs_texture_t *texture = gs_texrender_get_texture(wrapper.texture);
	setTextureBytes(wrapper, texture ? bytesOf(texture) : 0);
	if (!texture) {
		return;
	}

	const bool linear = gs_get_linear_srgb();
	const bool srgb = gs_framebuffer_srgb_enabled();
	gs_enable_framebuffer_srgb(linear);
	if (linear) {
		gs_effect_set_texture_srgb(wrapper.image, texture);
	} else {
		gs_effect_set_texture(wrapper.image, texture);
	}
	gs_effect_set_float(wrapper.scale, wrapper.opacity);
	gs_blend_state_push();
	gs_enable_blending(true);
	gs_blend_function_separate(GS_BLEND_ONE, GS_BLEND_INVSRCALPHA, GS_BLEND_ONE, GS_BLEND_INVSRCALPHA);
	gs_matrix_push();
	gs_matrix_scale3f(1.0f / wrapper.across.scale, 1.0f / wrapper.down.scale, 1.0f);
	gs_matrix_translate3f(-wrapper.across.offset, -wrapper.down.offset, 0.0f);
	while (gs_effect_loop(wrapper.effect, "Draw")) {
		gs_draw_sprite(texture, 0, wrapper.across.pixels, wrapper.down.pixels);
	}
	gs_matrix_pop();
	gs_blend_state_pop();
	gs_enable_framebuffer_srgb(srgb);
}

// Null for a source of any other type.
OverlayOpacity *wrapperOf(obs_source_t *source)
{
	const char *id = source ? obs_source_get_unversioned_id(source) : nullptr;
	if (!id || std::strcmp(id, kOverlayOpacityId) != 0) {
		return nullptr;
	}
	return static_cast<OverlayOpacity *>(obs_obj_get_data(source));
}

void freeEffectPath(void *typeData) noexcept
{
	const std::unique_ptr<std::string> effectPath(static_cast<std::string *>(typeData));
}

} // namespace

void registerOverlayOpacity(std::string effectPath)
{
	auto typeData = std::make_unique<std::string>(std::move(effectPath));
	obs_source_info info = {};
	info.id = kOverlayOpacityId;
	info.type = OBS_SOURCE_TYPE_INPUT;
	info.output_flags = OBS_SOURCE_VIDEO | OBS_SOURCE_CUSTOM_DRAW | OBS_SOURCE_SRGB | OBS_SOURCE_CAP_DISABLED;
	info.get_name = name;
	info.create = create;
	info.destroy = destroy;
	info.get_width = width;
	info.get_height = height;
	info.enum_active_sources = enumSources;
	info.enum_all_sources = enumSources;
	info.video_get_color_space = colorSpace;
	info.video_tick = tick;
	info.video_render = render;
	// libobs frees it with the type at shutdown, or at once when it refuses the type.
	info.type_data = typeData.release();
	info.free_type_data = freeEffectPath;
	obs_register_source(&info);
}

obs_source_t *createOverlayOpacity(obs_source_t *target, int32_t opacity)
{
	if (!target) {
		return nullptr;
	}
	OBSDataAutoRelease settings = obs_data_create();
	obs_data_set_string(settings, kTargetKey, obs_source_get_uuid(target));
	obs_data_set_int(settings, kOpacityKey, opacity);
	obs_source_t *source = obs_source_create_private(kOverlayOpacityId, obs_source_get_name(target), settings);
	if (source && !obs_obj_get_data(source)) {
		obs_source_release(source);
		return nullptr;
	}
	return source;
}

void setOverlayOpacity(obs_source_t *source, int32_t opacity) noexcept
{
	if (OverlayOpacity *wrapper = wrapperOf(source)) {
		wrapper->opacity = shareOf(opacity);
	}
}

obs_source_t *overlayTarget(obs_source_t *source)
{
	const OverlayOpacity *wrapper = wrapperOf(source);
	return wrapper ? wrapper->target : source;
}

uint64_t overlayTextureBytes() noexcept
{
	return allTextureBytes();
}

} // namespace tapeloop::obs
