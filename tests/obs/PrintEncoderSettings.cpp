// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

// Prints the settings the policy gives each encoder it can choose, one per line, as
// "<encoder id> <int, bool or string> <key> <value>", for check-encoder-settings.

#include "core/EncoderPolicy.hpp"

#include <algorithm>
#include <cstdint>
#include <iostream>
#include <string>
#include <variant>
#include <vector>

using tapeloop::EncoderInfo;
using tapeloop::Vendor;

namespace {

// Far more than there are vendors.
constexpr int kVendorLimit = 32;

EncoderInfo makeEncoder(const char *id, const char *codec, Vendor vendor)
{
	return {id, codec, vendor, vendor != Vendor::Apple && vendor != Vendor::Software};
}

// The encoders OBS 32.0.4 offers of each vendor. A switch without a default, so that a
// new vendor does not compile until it has a place here. The policy takes none of the
// AV1 ones, and if it ever does they are printed with the rest.
std::vector<EncoderInfo> encodersOf(Vendor vendor)
{
	switch (vendor) {
	case Vendor::Nvidia:
		return {makeEncoder("obs_nvenc_h264_tex", "h264", vendor),
			makeEncoder("obs_nvenc_hevc_tex", "hevc", vendor),
			makeEncoder("obs_nvenc_av1_tex", "av1", vendor)};
	case Vendor::Intel:
		return {makeEncoder("obs_qsv11_v2", "h264", vendor), makeEncoder("obs_qsv11_hevc", "hevc", vendor),
			makeEncoder("obs_qsv11_av1", "av1", vendor)};
	case Vendor::Amd:
		return {makeEncoder("h264_texture_amf", "h264", vendor),
			makeEncoder("h265_texture_amf", "hevc", vendor), makeEncoder("av1_texture_amf", "av1", vendor)};
	case Vendor::Apple:
		return {makeEncoder("com.apple.videotoolbox.videoencoder.ave.avc", "h264", vendor),
			makeEncoder("com.apple.videotoolbox.videoencoder.ave.hevc", "hevc", vendor)};
	case Vendor::Software:
		return {makeEncoder("obs_x264", "h264", vendor)};
	case Vendor::Unknown:
		break;
	}
	return {};
}

bool contains(const std::vector<EncoderInfo> &encoders, const EncoderInfo &encoder)
{
	return std::any_of(encoders.begin(), encoders.end(),
			   [&](const EncoderInfo &other) { return other.id == encoder.id; });
}

void print(const EncoderInfo &encoder)
{
	for (const auto &[key, value] : tapeloop::buildReplaySettings(encoder, {})) {
		std::cout << encoder.id;
		if (const auto *number = std::get_if<int64_t>(&value)) {
			std::cout << " int " << key << ' ' << *number;
		} else if (const auto *flag = std::get_if<bool>(&value)) {
			std::cout << " bool " << key << ' ' << (*flag ? "true" : "false");
		} else {
			std::cout << " string " << key << ' ' << std::get<std::string>(value);
		}
		std::cout << '\n';
	}
}

} // namespace

int main()
{
	std::vector<EncoderInfo> encoders;
	for (int value = 0; value < kVendorLimit; ++value) {
		const Vendor vendor = static_cast<Vendor>(value);
		for (const EncoderInfo &encoder : encodersOf(vendor)) {
			if (tapeloop::encoderVendor(encoder.id) != vendor) {
				std::cerr << "The policy no longer knows the vendor of " << encoder.id << '\n';
				return 1;
			}
			encoders.push_back(encoder);
		}
	}

	const std::vector<EncoderInfo> automatic = tapeloop::replayEncoderCandidates(encoders, Vendor::Unknown, {});
	const std::vector<EncoderInfo> choices = tapeloop::replayEncoderChoices(encoders);
	for (const EncoderInfo &encoder : encoders) {
		if (contains(automatic, encoder) || contains(choices, encoder)) {
			print(encoder);
		}
	}
	return std::cout.flush() ? 0 : 1;
}
