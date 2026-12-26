// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "TestEncoders.hpp"

#include "AllocationCounter.hpp"

#include <obs-module.h>

#include <atomic>
#include <cstdint>
#include <new>
#include <optional>
#include <utility>

namespace tapeloop::test {
namespace {

int brokenState = 0;
int av1Initializations = 0;
std::atomic<bool> nvencEnabled{false};
std::atomic<bool> nvencFails{false};
std::atomic<bool> nvencStoreFails{false};
std::atomic<bool> nvencKeyframesHeld{false};
// How many frames later than the one before a frame comes while keyframes are held, about
// a second at the 60 fps of the fixture.
constexpr int64_t kHeldFrameSpan = 60;
std::atomic<bool> nvencDestroyHeld{false};
// Not a real HEVC frame; nothing decodes what the HEVC test encoder makes.
const uint8_t kHevcFrame[] = {0, 0, 0, 1, 0x26, 0x01, 0xaf};

const char *failingName(void *) noexcept
{
	return "Tapeloop failing test encoder";
}

const char *brokenName(void *) noexcept
{
	return "Tapeloop broken test encoder";
}

const char *av1Name(void *) noexcept
{
	return "Tapeloop AV1 test encoder";
}

const char *hevcName(void *) noexcept
{
	return "Tapeloop HEVC test encoder";
}

void *createNothing(obs_data_t *, obs_encoder_t *) noexcept
{
	return nullptr;
}

void *createSomething(obs_data_t *, obs_encoder_t *) noexcept
{
	return &brokenState;
}

void *createCounted(obs_data_t *, obs_encoder_t *) noexcept
{
	++av1Initializations;
	return &brokenState;
}

void destroy(void *) noexcept {}

const char *nvencName(void *) noexcept
{
	return "Tapeloop NVENC test encoder";
}

const char *reroutedName(void *) noexcept
{
	return "Tapeloop rerouted test encoder";
}

struct NvencState {
	obs_encoder_t *encoder = nullptr;
	int64_t frames = 0;
	int64_t lastPts = 0;
	// How far ahead of OBS's clock the packets are, in its timebase.
	int64_t ahead = 0;
};

thread_local obs_encoder_t *failedHere = nullptr;

void *createNvenc(obs_data_t *, obs_encoder_t *encoder) noexcept
{
	return nvencEnabled ? new (std::nothrow) NvencState{.encoder = encoder} : nullptr;
}

void destroyNvenc(void *data) noexcept
{
	nvencDestroyHeld.wait(true);
	delete static_cast<NvencState *>(data);
}

void *reroute(obs_data_t *, obs_encoder_t *encoder) noexcept
{
	return obs_encoder_create_rerouted(encoder, kNvencH264Id);
}

bool encodeNvenc(void *data, encoder_frame *frame, encoder_packet *packet, bool *received) noexcept
{
	if (nvencFails) {
		return false;
	}
	auto &state = *static_cast<NvencState *>(data);
	const bool held = nvencKeyframesHeld;
	if (held) {
		state.ahead += kHeldFrameSpan * (frame->pts - state.lastPts);
	}
	state.lastPts = frame->pts;
	packet->data = const_cast<uint8_t *>(kHevcFrame);
	packet->size = sizeof(kHevcFrame);
	packet->pts = frame->pts + state.ahead;
	packet->dts = packet->pts;
	packet->keyframe = state.frames++ % 30 == 0 && !held;
	packet->type = OBS_ENCODER_VIDEO;
	*received = true;
	// Storing a keyframe after the first seals a GOP, which allocates.
	if (packet->keyframe && state.frames > 1 && nvencStoreFails.exchange(false)) {
		thread_local std::optional<AllocationFailure> failure;
		failure.emplace(0);
	}
	return true;
}

bool encodeNvencTexture(void *data, encoder_texture *, int64_t pts, uint64_t lockKey, uint64_t *nextKey,
			encoder_packet *packet, bool *received) noexcept
{
	*nextKey = lockKey;
	encoder_frame frame = {};
	frame.pts = pts;
	if (encodeNvenc(data, &frame, packet, received)) {
		return true;
	}
	failedHere = static_cast<NvencState *>(data)->encoder;
	return false;
}

bool fail(void *, encoder_frame *, encoder_packet *, bool *) noexcept
{
	return false;
}

bool encodeKeyframe(void *, encoder_frame *frame, encoder_packet *packet, bool *received) noexcept
{
	packet->data = const_cast<uint8_t *>(kHevcFrame);
	packet->size = sizeof(kHevcFrame);
	packet->pts = frame->pts;
	packet->dts = frame->pts;
	packet->keyframe = true;
	packet->type = OBS_ENCODER_VIDEO;
	*received = true;
	return true;
}

bool encodeTextureKeyframe(void *data, encoder_texture *, int64_t pts, uint64_t lockKey, uint64_t *nextKey,
			   encoder_packet *packet, bool *received) noexcept
{
	*nextKey = lockKey;
	encoder_frame frame = {};
	frame.pts = pts;
	return encodeKeyframe(data, &frame, packet, received);
}

obs_encoder_info videoEncoder(const char *id, const char *codec)
{
	obs_encoder_info info = {};
	info.id = id;
	info.type = OBS_ENCODER_VIDEO;
	info.codec = codec;
	info.destroy = destroy;
	info.encode = fail;
	return info;
}

obs_encoder_info nvencEncoder(const char *id, const char *codec)
{
	obs_encoder_info info = videoEncoder(id, codec);
	info.get_name = nvencName;
	info.create = createNvenc;
	info.destroy = destroyNvenc;
	info.encode = encodeNvenc;
	return info;
}

} // namespace

void registerTestEncoders()
{
	obs_encoder_info failing = videoEncoder(kFailingEncoderId, "h264");
	failing.get_name = failingName;
	failing.create = createNothing;
	obs_register_encoder(&failing);

	obs_encoder_info broken = videoEncoder(kBrokenEncoderId, "h264");
	broken.get_name = brokenName;
	broken.create = createSomething;
	obs_register_encoder(&broken);

	av1Initializations = 0;
	obs_encoder_info av1 = videoEncoder(kAv1EncoderId, "av1");
	av1.get_name = av1Name;
	av1.create = createCounted;
	obs_register_encoder(&av1);

	obs_encoder_info hevc = videoEncoder(kHevcEncoderId, "hevc");
	hevc.get_name = hevcName;
	hevc.create = createSomething;
	hevc.encode = encodeKeyframe;
	obs_register_encoder(&hevc);

	obs_encoder_info texture = hevc;
	texture.id = kHevcTextureEncoderId;
	texture.caps = OBS_ENCODER_CAP_PASS_TEXTURE;
	texture.encode_texture2 = encodeTextureKeyframe;
	obs_register_encoder(&texture);

	nvencEnabled = false;
	nvencFails = false;
	nvencStoreFails = false;
	nvencKeyframesHeld = false;
	nvencDestroyHeld = false;
	for (const auto &[id, codec] : {std::pair{kNvencHevcId, "hevc"}, std::pair{kNvencH264Id, "h264"}}) {
		const obs_encoder_info nvenc = nvencEncoder(id, codec);
		obs_register_encoder(&nvenc);
	}

	obs_encoder_info rerouted = videoEncoder(kReroutedEncoderId, "h264");
	rerouted.get_name = reroutedName;
	rerouted.create = reroute;
	rerouted.caps = OBS_ENCODER_CAP_PASS_TEXTURE;
	rerouted.encode_texture2 = encodeTextureKeyframe;
	obs_register_encoder(&rerouted);
}

void registerTestTextureNvenc()
{
	obs_encoder_info nvenc = nvencEncoder(kNvencTextureId, "h264");
	nvenc.caps = OBS_ENCODER_CAP_PASS_TEXTURE;
	nvenc.encode_texture2 = encodeNvencTexture;
	obs_register_encoder(&nvenc);
}

void enableTestNvenc()
{
	nvencEnabled = true;
}

void failTestNvenc(bool fail)
{
	nvencFails = fail;
}

obs_encoder_t *failedOnTextures() noexcept
{
	return failedHere;
}

void holdTestNvencKeyframes(bool hold)
{
	nvencKeyframesHeld = hold;
}

void holdTestNvencDestroy(bool hold)
{
	nvencDestroyHeld = hold;
	nvencDestroyHeld.notify_all();
}

void failTestNvencStore()
{
	nvencStoreFails = true;
}

int av1EncoderInitializations()
{
	return av1Initializations;
}

} // namespace tapeloop::test
