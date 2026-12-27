// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

#include "core/MediaTime.hpp"

#include <chrono>
#include <cstdint>
#include <map>
#include <span>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace tapeloop {

// Software is obs_x264, the only software encoder the policy knows; Apple is
// VideoToolbox's hardware encoders.
enum class Vendor { Unknown, Nvidia, Intel, Amd, Apple, Software };

// From obs_enum_encoder_types and obs_get_encoder_caps.
struct EncoderInfo {
	std::string id;
	// As obs_get_encoder_codec reports it: "h264", "hevc" or "av1".
	std::string codec;
	Vendor vendor = Vendor::Unknown;
	bool passTexture = false;
	bool deprecated = false;
	bool internal = false;
};

// Only Texture is the optimal path; the plugin says so where it uses another.
enum class EncoderPath {
	Texture,
	Readback,
	Software,
};

enum class ReadbackReason {
	None,
	OtherAdapter,
	NoTextureInput,
	NoTextures,
};

// A texture encoder of another vendor's adapter takes frames through memory too: OBS 32's
// QuickSync, for one, hands itself over to its non-texture variant when OBS renders
// elsewhere. VideoToolbox takes no textures, but counts as Texture where OBS renders on
// Apple's adapter, as the best path there is.
EncoderPath encoderPathOf(const EncoderInfo &encoder, Vendor renderVendor, bool nv12Textures) noexcept;
// The first reason in the order of the enum when several hold.
ReadbackReason readbackReasonOf(const EncoderInfo &encoder, Vendor renderVendor, bool nv12Textures) noexcept;

// VideoToolbox ids cannot be told apart from its software encoders and all count as
// Apple.
Vendor encoderVendor(std::string_view id);

// From the name its driver reports.
Vendor adapterVendor(std::string_view name);

struct EncoderPreferences {
	// HEVC gives the same picture at a lower bitrate, so less memory per buffer and
	// less disk per replay.
	bool preferHevc = true;
	// Empty for the automatic order.
	std::string chosen;
	// Hardware encoders of another vendor than the adapter OBS renders on, whose
	// frames travel through memory.
	bool otherAdapters = true;
};

// Best first: texture encoders of the render vendor, the other hardware encoders, x264,
// with HEVC right before H.264 within a vendor. The user's choice goes before all of
// them, even one this order leaves out.
std::vector<EncoderInfo> replayEncoderCandidates(std::span<const EncoderInfo> encoders, Vendor renderVendor,
						 const EncoderPreferences &preferences);

// Of a known vendor only, since the others get no settings without B-frames.
std::vector<EncoderInfo> replayEncoderChoices(std::span<const EncoderInfo> encoders);

// The H.264 encoders of the failed one's vendor take its place, or an earlier one if they
// had it.
std::vector<EncoderInfo> candidatesAfterHevcFailure(std::span<const EncoderInfo> candidates,
						    std::span<const EncoderInfo> encoders, std::string_view failedId);

struct ReplayEncoderParams {
	int64_t width = 1920;
	int64_t height = 1080;
	// In seconds: {1001, 60000} is 59.94 fps.
	Rational frameDuration{1, 60};

	// For H.264 at 1080p60, scaled by pixel rate. HEVC's share is still to be
	// measured.
	int32_t referenceBitrateKbps = 30'000;
	int32_t hevcBitratePercent = 60;
	int32_t maxBitrateKbps = 100'000;
	// Some encoders take the GOP length only in whole seconds, and get fallbackGop.
	Nanoseconds gop = std::chrono::milliseconds(500);
	Nanoseconds fallbackGop = std::chrono::seconds(1);
};

using SettingValue = std::variant<int64_t, bool, std::string>;
// To be written as user values: some plugins ignore keys that only have a default.
using EncoderSettings = std::map<std::string, SettingValue>;

EncoderSettings buildReplaySettings(const EncoderInfo &encoder, const ReplayEncoderParams &params);

int64_t replayBitrateKbps(const ReplayEncoderParams &params, std::string_view codec);
// With room for the bitrate to run over its target.
size_t replayByteBudget(int64_t bitrateKbps, Nanoseconds length);
// The budget without that room.
size_t nominalReplayBytes(size_t byteBudget) noexcept;
int64_t gopFrames(Nanoseconds gop, Rational frameDuration);

} // namespace tapeloop
