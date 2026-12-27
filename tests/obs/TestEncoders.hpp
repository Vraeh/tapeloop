// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

namespace tapeloop::test {

// An H.264 video encoder that never initializes, as a hardware encoder without its
// device does.
inline constexpr const char *kFailingEncoderId = "tapeloop_test_failing";
// An H.264 video encoder that initializes and then fails on its first frame, which
// libobs reports to the output as a null packet.
inline constexpr const char *kBrokenEncoderId = "tapeloop_test_broken";
// An AV1 video encoder, a codec replays do not hold, that fails on its first frame.
inline constexpr const char *kAv1EncoderId = "tapeloop_test_av1";
// An HEVC video encoder that makes every frame a keyframe of a few made-up bytes.
inline constexpr const char *kHevcEncoderId = "tapeloop_test_hevc";
// The same, taking OBS's textures as hardware encoders do when OBS has NV12 textures.
inline constexpr const char *kHevcTextureEncoderId = "tapeloop_test_hevc_texture";

// Encoders under the ids of NVENC, which the harness has no driver for, without its
// texture path: a keyframe of a few made-up bytes every 30 frames. They refuse to start
// until enableTestNvenc, so that on a hardware render adapter, where the automatic order
// would try them, the tests that do not use them get x264 as before.
inline constexpr const char *kNvencHevcId = "obs_nvenc_hevc_tex";
inline constexpr const char *kNvencH264Id = "obs_nvenc_h264_tex";

void registerTestEncoders();
void enableTestNvenc();
// Every frame fails to encode while set.
void failTestNvenc(bool fail);
// While set, no frame is a keyframe and each one comes a second after the one before, so
// that a GOP grows as long in a moment as it would in real time.
void holdTestNvencKeyframes(bool hold);
// An encoder destroyed while set waits until it is no longer: libobs's thread that stops
// the encoder stays in there with the encoder's lock held.
void holdTestNvencDestroy(bool hold);
// The next keyframe makes the first allocation after it on the encoder's thread fail,
// which is the one that stores it in the buffer.
void failTestNvencStore();
// The next frame takes a second to encode. More come meanwhile than OBS keeps for an encoder,
// so it skips some.
void delayTestNvenc();

// How many times libobs initialized an encoder of kAv1EncoderId since
// registerTestEncoders.
int av1EncoderInitializations();

} // namespace tapeloop::test
