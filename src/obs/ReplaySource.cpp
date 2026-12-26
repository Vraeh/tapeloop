// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "obs/ReplaySource.hpp"

#include "obs/PictureRenderer.hpp"
#ifdef _WIN32
#include "obs/SharedPictures.hpp"
#endif

#include <obs-module.h>
#include <util/platform.h>

#include <cmath>
#include <cstring>
#include <memory>
#include <utility>

namespace tapeloop::obs {
namespace {

// What the type was registered with.
struct ReplayType {
	ReplayPlayer::DecoderFactory decoders;
	std::optional<PlayerMemory> memory;
	GpuPicturesFactory pictures;
};

// Lives and dies inside the graphics context, for the renderer and the GPU pictures.
struct ReplaySource {
	explicit ReplaySource(const ReplayType &type)
		: gpu(type.pictures()),
		  player(type.decoders,
			 type.memory ? *type.memory : playerMemory(renderAdapterMemory(), os_get_sys_total_size()),
			 gpu.get())
	{
	}

	std::unique_ptr<GpuPictures> gpu;
	ReplayPlayer player;
	PictureRenderer renderer;
};

std::unique_ptr<ReplaySource> makeSource(const ReplayType &type) noexcept
{
	try {
		return std::make_unique<ReplaySource>(type);
	} catch (...) {
		return nullptr;
	}
}

const char *name(void *) noexcept
{
	return "Tapeloop replay player";
}

void *create(obs_data_t *, obs_source_t *source) noexcept
{
	const auto *type = static_cast<const ReplayType *>(obs_source_get_type_data(source));
	if (!type) {
		return nullptr;
	}
	obs_enter_graphics();
	std::unique_ptr<ReplaySource> replay = makeSource(*type);
	obs_leave_graphics();
	if (!replay) {
		return nullptr;
	}
	if (!replay->player.start()) {
		obs_enter_graphics();
		replay.reset();
		obs_leave_graphics();
		return nullptr;
	}
	return replay.release();
}

void destroy(void *data) noexcept
{
	std::unique_ptr<ReplaySource> replay(static_cast<ReplaySource *>(data));
	// Outside the graphics context: the frame being decoded may take a while.
	replay->player.stop();
	obs_enter_graphics();
	replay.reset();
	obs_leave_graphics();
}

uint32_t width(void *data) noexcept
{
	return static_cast<ReplaySource *>(data)->player.state().width;
}

uint32_t height(void *data) noexcept
{
	return static_cast<ReplaySource *>(data)->player.state().height;
}

void tick(void *data, float seconds) noexcept
{
	// The controls given since the last tick apply even when no time passed.
	const Nanoseconds elapsed{
		std::isfinite(seconds) && seconds > 0.0f ? std::llround(static_cast<double>(seconds) * 1e9) : 0};
	static_cast<ReplaySource *>(data)->player.tick(elapsed);
}

void render(void *data, gs_effect_t *) noexcept
{
	auto &replay = *static_cast<ReplaySource *>(data);
	// At the size the source reports, which is what it was placed by. That is zero until a
	// tick finds a picture to draw, and one that came since is drawn at its own size.
	const PlayerState state = replay.player.state();
	replay.player.render(replay.renderer, state.width, state.height);
}

void freeType(void *typeData) noexcept
{
	const std::unique_ptr<ReplayType> type(static_cast<ReplayType *>(typeData));
}

} // namespace

std::unique_ptr<GpuPictures> makeGpuPictures()
{
#ifdef _WIN32
	return std::make_unique<SharedPictures>();
#else
	return nullptr;
#endif
}

PlayerMemory playerMemory(const std::optional<AdapterMemory> &adapter, uint64_t system) noexcept
{
	PlayerMemory memory;
	if (system != 0) {
		memory.sizes.system = system;
	}
	if (adapter && !adapter->integrated && adapter->dedicated >= kDefaultDecodedCacheBytes) {
		memory.sizes.dedicatedVideo = adapter->dedicated;
		memory.onGpu = FrameMemory::Video;
	}
	return memory;
}

void registerReplaySource(ReplayPlayer::DecoderFactory decoders, std::optional<PlayerMemory> memory,
			  GpuPicturesFactory pictures)
{
	auto typeData = std::make_unique<ReplayType>(ReplayType{std::move(decoders), memory, pictures});
	obs_source_info info = {};
	info.id = kReplaySourceId;
	info.type = OBS_SOURCE_TYPE_INPUT;
	info.output_flags = OBS_SOURCE_VIDEO | OBS_SOURCE_CUSTOM_DRAW | OBS_SOURCE_SRGB | OBS_SOURCE_CAP_DISABLED;
	info.get_name = name;
	info.create = create;
	info.destroy = destroy;
	info.get_width = width;
	info.get_height = height;
	info.video_tick = tick;
	info.video_render = render;
	// libobs frees it with the type at shutdown, or at once when it refuses the type.
	info.type_data = typeData.release();
	info.free_type_data = freeType;
	obs_register_source(&info);
}

obs_source_t *createReplaySource(const char *sourceName)
{
	obs_source_t *source = obs_source_create_private(kReplaySourceId, sourceName, nullptr);
	if (source && !obs_obj_get_data(source)) {
		obs_source_release(source);
		return nullptr;
	}
	return source;
}

ReplayPlayer *replayPlayer(obs_source_t *source)
{
	const char *id = source ? obs_source_get_unversioned_id(source) : nullptr;
	if (!id || std::strcmp(id, kReplaySourceId) != 0) {
		return nullptr;
	}
	auto *replay = static_cast<ReplaySource *>(obs_obj_get_data(source));
	return replay ? &replay->player : nullptr;
}

} // namespace tapeloop::obs
