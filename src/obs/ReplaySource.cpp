// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "obs/ReplaySource.hpp"

#include "obs/PictureRenderer.hpp"
#ifdef _WIN32
#include "obs/SharedPictures.hpp"
#endif

#include <obs-module.h>
#include <util/platform.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstring>
#include <memory>
#include <ratio>
#include <utility>

namespace tapeloop::obs {
namespace {

// What the type was registered with.
struct ReplayType {
	ReplayPlayer::DecoderFactory decoders;
	std::optional<PlayerMemory> memory;
	GpuPicturesFactory pictures;
	ReplayPlayer::AudioDecoderFactory audioDecoders;
};

// Hands the player's audio to a source, which is not kept alive by it.
class SourceSink final : public AudioSink {
public:
	explicit SourceSink(obs_source_t *source) noexcept : source_(source) {}

	void push(const AudioChunk &chunk) noexcept override
	{
		if (chunk.time - end_ > kLongSilence && !leadIn(chunk)) {
			return;
		}
		output(chunk);
		end_ = chunk.time + framesToTime(chunk.frames, chunk.sampleRate);
		leftOut_ = {};
	}

private:
	// libobs puts the audio of a source whose last ended over 2 s before (MAX_TS_VAR) at the
	// time it comes, not at its own, and all that follows right after it.
	static constexpr Nanoseconds kLongSilence = std::chrono::seconds(1);

	// More than the distance from the end of the last audio at which libobs still appends what
	// comes, whatever its time (TS_SMOOTHING_THRESHOLD).
	static constexpr Nanoseconds kOverlap = std::chrono::milliseconds(100);

	static constexpr Nanoseconds kMostLeftOut = std::chrono::milliseconds(250);

	// Silence from now until past the start of the chunk. libobs puts it at the time of the call,
	// and a chunk that began at its end would be as late as that call was. One that begins well
	// before goes at its own time, in place of the rest of the silence. False, with nothing done,
	// to leave the chunk out because it is late already, in a frame that others held up: at its
	// own time libobs would hold back the whole program for it, and at that of the call all that
	// follows would be late. So the sound starts with the first chunk in time, without its fade.
	// Where every frame is held up none would come, so after a while a late one goes too.
	bool leadIn(const AudioChunk &chunk) noexcept
	{
		static constexpr std::array<float, AudioTimeline::kMaxChunkFrames> kZeros{};
		const Nanoseconds now(static_cast<int64_t>(os_gettime_ns()));
		if (chunk.time <= now && leftOut_ < kMostLeftOut) {
			leftOut_ += framesToTime(chunk.frames, chunk.sampleRate);
			return false;
		}
		const int64_t frames = (chunk.time + kOverlap - now).count() * chunk.sampleRate / std::nano::den;
		AudioChunk silence = chunk;
		silence.planes.fill(kZeros.data());
		for (int64_t done = 0; done < frames; done += silence.frames) {
			silence.time = now + framesToTime(static_cast<uint64_t>(done), chunk.sampleRate);
			silence.frames =
				static_cast<uint32_t>(std::min<int64_t>(frames - done, AudioTimeline::kMaxChunkFrames));
			output(silence);
		}
		return true;
	}

	void output(const AudioChunk &chunk) noexcept
	{
		obs_source_audio audio = {};
		static_assert(kMaxPcmChannels <= MAX_AV_PLANES);
		for (size_t channel = 0; channel < chunk.channels; ++channel) {
			// NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): libobs takes the planes of every format as bytes.
			audio.data[channel] = reinterpret_cast<const uint8_t *>(chunk.planes[channel]);
		}
		audio.frames = chunk.frames;
		audio.speakers = static_cast<speaker_layout>(chunk.layout);
		audio.format = AUDIO_FORMAT_FLOAT_PLANAR;
		audio.samples_per_sec = chunk.sampleRate;
		audio.timestamp = static_cast<uint64_t>(chunk.time.count());
		obs_source_output_audio(source_, &audio);
	}

	obs_source_t *source_;
	Nanoseconds end_{0};
	// The late audio left out since the last that went.
	Nanoseconds leftOut_{0};
};

// Lives and dies inside the graphics context, for the renderer and the GPU pictures.
struct ReplaySource {
	ReplaySource(const ReplayType &type, obs_source_t *source)
		: gpu(type.pictures()),
		  player(type.decoders,
			 type.memory ? *type.memory : playerMemory(renderAdapterMemory(), os_get_sys_total_size()),
			 gpu.get(), steadyTime, type.audioDecoders),
		  sound(source)
	{
	}

	std::unique_ptr<GpuPictures> gpu;
	ReplayPlayer player;
	PictureRenderer renderer;
	// To the source that carries the sound to OBS's mix, this one.
	SourceSink sound;
	// The rate of OBS's audio that the player has its own for, zero before the first.
	uint32_t audioRate = 0;
};

std::unique_ptr<ReplaySource> makeSource(const ReplayType &type, obs_source_t *source) noexcept
{
	try {
		return std::make_unique<ReplaySource>(type, source);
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
	std::unique_ptr<ReplaySource> replay = makeSource(*type, source);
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

// Whether OBS has audio and the player is ready for its rate, which OBS sets when it starts.
bool audioReady(ReplaySource &replay) noexcept
{
	obs_audio_info audio = {};
	if (!obs_get_audio_info(&audio)) {
		return false;
	}
	if (audio.samples_per_sec != replay.audioRate && replay.player.resetAudio(audio.samples_per_sec)) {
		replay.audioRate = audio.samples_per_sec;
	}
	return replay.audioRate == audio.samples_per_sec;
}

void tick(void *data, float seconds) noexcept
{
	// The controls given since the last tick apply even when no time passed.
	const Nanoseconds elapsed{
		std::isfinite(seconds) && seconds > 0.0f ? std::llround(static_cast<double>(seconds) * 1e9) : 0};
	auto &replay = *static_cast<ReplaySource *>(data);
	const AudioOutput output{Nanoseconds(static_cast<int64_t>(obs_get_video_frame_time())),
				 Nanoseconds(static_cast<int64_t>(obs_get_frame_interval_ns())), &replay.sound};
	replay.player.tick(elapsed, audioReady(replay) ? &output : nullptr);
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
			  GpuPicturesFactory pictures, ReplayPlayer::AudioDecoderFactory audioDecoders)
{
	auto typeData = std::make_unique<ReplayType>(
		ReplayType{std::move(decoders), memory, pictures, std::move(audioDecoders)});
	obs_source_info info = {};
	info.id = kReplaySourceId;
	info.type = OBS_SOURCE_TYPE_INPUT;
	info.output_flags = OBS_SOURCE_VIDEO | OBS_SOURCE_AUDIO | OBS_SOURCE_CUSTOM_DRAW | OBS_SOURCE_SRGB |
			    OBS_SOURCE_CAP_DISABLED;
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
