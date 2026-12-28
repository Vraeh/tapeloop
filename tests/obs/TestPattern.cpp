// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "TestPattern.hpp"

#include <obs-module.h>
#include <util/platform.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <initializer_list>
#include <new>
#include <string_view>
#include <vector>

namespace tapeloop::test {
namespace {

constexpr uint32_t kGrey = 0xff808080;
constexpr uint32_t kWhite = 0xffffffff;
constexpr uint32_t kBlack = 0xff000000;
constexpr uint32_t kBarWidth = 16;
constexpr uint32_t kBarStep = 8;
constexpr uint32_t kFileWidth = 320;
constexpr uint32_t kFileHeight = 180;
constexpr uint32_t kToneRate = 48000;
// The most that one tick writes.
constexpr size_t kToneBlock = kToneRate / 10;

// The size changes on the thread that updates the settings while the graphics thread
// draws.
struct TestPattern {
	obs_source_t *source = nullptr;
	std::atomic<uint32_t> width{0};
	std::atomic<uint32_t> height{0};
	std::atomic<uint32_t> shownWidth{0};
	std::atomic<uint32_t> shownHeight{0};
	std::atomic<bool> sizeOnlyWhenShown{false};
	std::atomic<bool> sizeOfLastShown{false};
	std::atomic<bool> sizeOnlyWhenActive{false};
	std::atomic<bool> restartOnActivate{false};
	std::atomic<int64_t> durationMs{0};
	std::atomic<uint64_t> opensAt{0};
	std::atomic<float> toneLevel{0.0f};
	std::vector<float> toneSamples = std::vector<float>(kToneBlock);
	std::atomic<obs_media_state> state{OBS_MEDIA_STATE_NONE};
	bool playable = true;
	bool pictured = true;
	uint32_t frame = 0;

	bool hidden() const noexcept
	{
		return (sizeOnlyWhenShown && !obs_source_showing(source)) ||
		       (sizeOnlyWhenActive && !obs_source_active(source));
	}
};

// The bar fills the top three quarters, the frame number the bottom quarter.
uint32_t bitsTop(uint32_t height)
{
	return height - height / 4;
}

void fill(gs_eparam_t *color, uint32_t argb, uint32_t x, uint32_t y, uint32_t width, uint32_t height)
{
	gs_effect_set_color(color, argb);
	gs_matrix_push();
	gs_matrix_translate3f(static_cast<float>(x), static_cast<float>(y), 0.0f);
	gs_draw_sprite(nullptr, 0, width, height);
	gs_matrix_pop();
}

const char *name(void *) noexcept
{
	return "Tapeloop test pattern";
}

void update(void *data, obs_data_t *settings) noexcept
{
	auto *pattern = static_cast<TestPattern *>(data);
	pattern->width = static_cast<uint32_t>(std::max<long long>(obs_data_get_int(settings, "width"), 0));
	pattern->height = static_cast<uint32_t>(std::max<long long>(obs_data_get_int(settings, "height"), 0));
	pattern->sizeOnlyWhenShown = obs_data_get_bool(settings, "size_only_when_shown");
	pattern->sizeOfLastShown = obs_data_get_bool(settings, "size_of_last_shown");
	pattern->sizeOnlyWhenActive = obs_data_get_bool(settings, "size_only_when_active");
	pattern->restartOnActivate = obs_data_get_bool(settings, "restart_on_activate");
	pattern->durationMs = obs_data_get_int(settings, "duration_ms");
	pattern->toneLevel = static_cast<float>(obs_data_get_double(settings, "tone_level"));
	const auto openAfter =
		static_cast<uint64_t>(std::max<long long>(obs_data_get_int(settings, "open_after_ms"), 0));
	pattern->opensAt = os_gettime_ns() + openAfter * 1'000'000;
}

const char *mediaName(void *) noexcept
{
	return "Tapeloop test media";
}

void mediaDefaults(obs_data_t *settings) noexcept
{
	obs_data_set_default_bool(settings, "restart_on_activate", true);
}

// As OBS's media source, which starts over from the beginning when it goes on air.
void mediaActivate(void *data) noexcept
{
	auto *pattern = static_cast<TestPattern *>(data);
	if (pattern->restartOnActivate) {
		pattern->state = OBS_MEDIA_STATE_PLAYING;
		obs_source_media_started(pattern->source);
	}
}

// As OBS's media source, which plays from the beginning if it is showing, and says so.
void mediaRestart(void *data) noexcept
{
	auto *pattern = static_cast<TestPattern *>(data);
	if (obs_source_showing(pattern->source)) {
		pattern->state = OBS_MEDIA_STATE_PLAYING;
		obs_source_media_started(pattern->source);
	}
}

int64_t mediaDuration(void *data) noexcept
{
	const TestPattern &pattern = *static_cast<TestPattern *>(data);
	return os_gettime_ns() >= pattern.opensAt ? pattern.durationMs.load() : 0;
}

int64_t mediaTime(void *data) noexcept
{
	const TestPattern &pattern = *static_cast<TestPattern *>(data);
	return pattern.playable && os_gettime_ns() >= pattern.opensAt ? 1 : 0;
}

obs_media_state mediaState(void *data) noexcept
{
	return static_cast<TestPattern *>(data)->state;
}

void readFile(TestPattern &pattern, const char *path) noexcept
{
	char content[32];
	size_t size = 0;
	FILE *file = os_fopen(path, "rb");
	if (file) {
		size = std::fread(content, 1, sizeof(content), file);
		std::fclose(file);
	}
	const std::string_view held(content, size);
	pattern.playable = file && held != kUnplayableFile;
	pattern.pictured = pattern.playable && held != kSoundOnlyFile;
	if (!pattern.playable) {
		pattern.state = OBS_MEDIA_STATE_ENDED;
	}
}

void browserDefaults(obs_data_t *settings) noexcept
{
	obs_data_set_default_bool(settings, "restart_when_active", false);
}

void vlcDefaults(obs_data_t *settings) noexcept
{
	obs_data_set_default_string(settings, "playback_behavior", "stop_restart");
}

void slideshowDefaults(obs_data_t *settings) noexcept
{
	obs_data_set_default_string(settings, "playback_behavior", "always_play");
}

void *create(obs_data_t *settings, obs_source_t *source) noexcept
{
	auto *pattern = new (std::nothrow) TestPattern;
	if (pattern) {
		pattern->source = source;
		update(pattern, settings);
	}
	return pattern;
}

void *createMedia(obs_data_t *settings, obs_source_t *source) noexcept
{
	const char *path = obs_data_get_string(settings, "local_file");
	const bool fromFile = *path != '\0';
	if (fromFile) {
		obs_data_set_default_int(settings, "width", kFileWidth);
		obs_data_set_default_int(settings, "height", kFileHeight);
	}
	void *data = create(settings, source);
	if (data && fromFile) {
		readFile(*static_cast<TestPattern *>(data), path);
	}
	return data;
}

void destroy(void *data) noexcept
{
	delete static_cast<TestPattern *>(data);
}

uint32_t width(void *data) noexcept
{
	const TestPattern &pattern = *static_cast<TestPattern *>(data);
	if (pattern.sizeOfLastShown) {
		return pattern.shownWidth;
	}
	return pattern.hidden() ? 0 : pattern.width.load();
}

uint32_t height(void *data) noexcept
{
	const TestPattern &pattern = *static_cast<TestPattern *>(data);
	if (pattern.sizeOfLastShown) {
		return pattern.shownHeight;
	}
	return pattern.hidden() ? 0 : pattern.height.load();
}

bool hasPicture(const TestPattern &pattern) noexcept
{
	return pattern.pictured && os_gettime_ns() >= pattern.opensAt;
}

uint32_t mediaWidth(void *data) noexcept
{
	return hasPicture(*static_cast<TestPattern *>(data)) ? width(data) : 0;
}

uint32_t mediaHeight(void *data) noexcept
{
	return hasPicture(*static_cast<TestPattern *>(data)) ? height(data) : 0;
}

// The audio of one tick.
void outputTone(obs_source_t *source, const std::vector<float> &samples, float seconds) noexcept
{
	const auto frames = std::min<size_t>(static_cast<size_t>(std::lround(seconds * kToneRate)), samples.size());
	obs_source_audio audio = {};
	audio.data[0] = reinterpret_cast<const uint8_t *>(samples.data());
	audio.data[1] = audio.data[0];
	audio.frames = static_cast<uint32_t>(frames);
	audio.speakers = SPEAKERS_STEREO;
	audio.format = AUDIO_FORMAT_FLOAT_PLANAR;
	audio.samples_per_sec = kToneRate;
	audio.timestamp = os_gettime_ns();
	obs_source_output_audio(source, &audio);
}

// Ticks run once per frame on the graphics thread, before any view renders the frame.
void tick(void *data, float) noexcept
{
	auto *pattern = static_cast<TestPattern *>(data);
	++pattern->frame;
	if (obs_source_showing(pattern->source)) {
		pattern->shownWidth = pattern->width.load();
		pattern->shownHeight = pattern->height.load();
	}
}

// As OBS's media source, which has audio only while it plays.
void mediaTick(void *data, float seconds) noexcept
{
	tick(data, seconds);
	auto *pattern = static_cast<TestPattern *>(data);
	const float level = pattern->toneLevel;
	if (level != 0.0f && pattern->state == OBS_MEDIA_STATE_PLAYING && obs_source_active(pattern->source)) {
		std::fill(pattern->toneSamples.begin(), pattern->toneSamples.end(), level);
		outputTone(pattern->source, pattern->toneSamples, seconds);
	}
}

void render(void *data, gs_effect_t *) noexcept
{
	const TestPattern &pattern = *static_cast<TestPattern *>(data);
	const uint32_t patternWidth = pattern.width;
	const uint32_t patternHeight = pattern.height;
	const uint32_t top = bitsTop(patternHeight);
	const uint32_t travel = patternWidth > kBarWidth ? patternWidth - kBarWidth : 1;
	const uint32_t barX = pattern.frame * kBarStep % travel;
	const uint32_t cellWidth = patternWidth / kFrameNumberBits;

	gs_effect_t *solid = obs_get_base_effect(OBS_EFFECT_SOLID);
	gs_eparam_t *color = gs_effect_get_param_by_name(solid, "color");
	while (gs_effect_loop(solid, "Solid")) {
		fill(color, kGrey, 0, 0, patternWidth, patternHeight);
		fill(color, kWhite, barX, 0, std::min(kBarWidth, patternWidth), top);
		for (int bit = 0; bit < kFrameNumberBits; ++bit) {
			const bool set = (pattern.frame >> (kFrameNumberBits - 1 - bit)) & 1;
			fill(color, set ? kWhite : kBlack, static_cast<uint32_t>(bit) * cellWidth, top, cellWidth,
			     patternHeight - top);
		}
	}
}

void mediaRender(void *data, gs_effect_t *effect) noexcept
{
	if (hasPicture(*static_cast<TestPattern *>(data))) {
		render(data, effect);
	}
}

// A white frame with a steady tone, written as one block of audio per tick.
constexpr uint32_t kToneWidth = 320;
constexpr uint32_t kToneHeight = 180;
constexpr float kToneLevel = 0.5f;

struct Tone {
	obs_source_t *source = nullptr;
	std::vector<float> samples = std::vector<float>(kToneBlock, kToneLevel);
};

const char *toneName(void *) noexcept
{
	return "Tapeloop test tone";
}

void *createTone(obs_data_t *, obs_source_t *source) noexcept
{
	auto *tone = new (std::nothrow) Tone;
	if (tone) {
		tone->source = source;
	}
	return tone;
}

void destroyTone(void *data) noexcept
{
	delete static_cast<Tone *>(data);
}

uint32_t toneWidth(void *) noexcept
{
	return kToneWidth;
}

uint32_t toneHeight(void *) noexcept
{
	return kToneHeight;
}

void toneTick(void *data, float seconds) noexcept
{
	const Tone &tone = *static_cast<Tone *>(data);
	outputTone(tone.source, tone.samples, seconds);
}

void toneRender(void *, gs_effect_t *) noexcept
{
	gs_effect_t *solid = obs_get_base_effect(OBS_EFFECT_SOLID);
	gs_eparam_t *color = gs_effect_get_param_by_name(solid, "color");
	while (gs_effect_loop(solid, "Solid")) {
		fill(color, kWhite, 0, 0, kToneWidth, kToneHeight);
	}
}

const char *silenceName(void *) noexcept
{
	return "Tapeloop test silence";
}

int silence = 0;

void *createSilence(obs_data_t *, obs_source_t *) noexcept
{
	return &silence;
}

void destroySilence(void *) noexcept {}

} // namespace

void registerSilence()
{
	obs_source_info info = {};
	info.id = kSilenceId;
	info.type = OBS_SOURCE_TYPE_INPUT;
	info.output_flags = OBS_SOURCE_AUDIO;
	info.get_name = silenceName;
	info.create = createSilence;
	info.destroy = destroySilence;
	obs_register_source(&info);
}

void registerTestPattern()
{
	obs_source_info info = {};
	info.id = kTestPatternId;
	info.type = OBS_SOURCE_TYPE_INPUT;
	// Custom draw: the pattern runs its own effect instead of being wrapped in the default one.
	info.output_flags = OBS_SOURCE_VIDEO | OBS_SOURCE_CUSTOM_DRAW;
	info.get_name = name;
	info.create = create;
	info.destroy = destroy;
	info.update = update;
	info.get_width = width;
	info.get_height = height;
	info.video_tick = tick;
	info.video_render = render;
	obs_register_source(&info);

	obs_source_info media = info;
	media.id = kMediaStandInId;
	media.get_name = mediaName;
	media.get_defaults = mediaDefaults;
	media.create = createMedia;
	media.output_flags |= OBS_SOURCE_AUDIO | OBS_SOURCE_CONTROLLABLE_MEDIA;
	media.activate = mediaActivate;
	media.media_restart = mediaRestart;
	media.media_get_duration = mediaDuration;
	media.media_get_time = mediaTime;
	media.media_get_state = mediaState;
	media.video_tick = mediaTick;
	media.get_width = mediaWidth;
	media.get_height = mediaHeight;
	media.video_render = mediaRender;
	obs_register_source(&media);

	struct StandIn {
		const char *id;
		void (*defaults)(obs_data_t *);
	};
	for (const StandIn &standIn :
	     {StandIn{kVlcStandInId, vlcDefaults}, StandIn{kSlideshowStandInId, slideshowDefaults},
	      StandIn{kImageStandInId, nullptr}}) {
		obs_source_info other = info;
		other.id = standIn.id;
		other.get_name = mediaName;
		other.get_defaults = standIn.defaults;
		obs_register_source(&other);
	}

	obs_source_info browser = info;
	browser.id = kBrowserStandInId;
	browser.get_name = mediaName;
	browser.get_defaults = browserDefaults;
	obs_register_source(&browser);
}

void registerTone()
{
	obs_source_info info = {};
	info.id = kToneId;
	info.type = OBS_SOURCE_TYPE_INPUT;
	info.output_flags = OBS_SOURCE_VIDEO | OBS_SOURCE_AUDIO | OBS_SOURCE_CUSTOM_DRAW;
	info.get_name = toneName;
	info.create = createTone;
	info.destroy = destroyTone;
	info.get_width = toneWidth;
	info.get_height = toneHeight;
	info.video_tick = toneTick;
	info.video_render = toneRender;
	obs_register_source(&info);
}

OBSSourceAutoRelease createTestPattern(uint32_t width, uint32_t height, const char *name)
{
	OBSDataAutoRelease settings = obs_data_create();
	obs_data_set_int(settings, "width", width);
	obs_data_set_int(settings, "height", height);
	return obs_source_create(kTestPatternId, name, settings, nullptr);
}

std::optional<uint32_t> readFrameNumber(const uint8_t *luma, ptrdiff_t stride, int width, int height)
{
	// Limited range puts black at 16 and white at 235; anything far from both means the
	// cell was not read where it was drawn.
	constexpr uint8_t kBlackBelow = 80;
	constexpr uint8_t kWhiteAbove = 176;

	const int top = static_cast<int>(bitsTop(static_cast<uint32_t>(height)));
	const int row = top + (height - top) / 2;
	const int cellWidth = width / kFrameNumberBits;
	uint32_t number = 0;
	for (int bit = 0; bit < kFrameNumberBits; ++bit) {
		const uint8_t value = luma[row * stride + bit * cellWidth + cellWidth / 2];
		if (value > kWhiteAbove) {
			number = (number << 1) | 1;
		} else if (value < kBlackBelow) {
			number <<= 1;
		} else {
			return std::nullopt;
		}
	}
	return number;
}

} // namespace tapeloop::test
