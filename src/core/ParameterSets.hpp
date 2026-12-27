// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

#include "core/Gop.hpp"

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace tapeloop {

// Found in the configuration once, so that what a packet costs does not grow with it: one
// from a replay file can be of any size.
class KnownParameterSets {
public:
	// Throws std::bad_alloc when memory runs out, and then holds none.
	void assign(VideoCodec codec, std::span<const uint8_t> config);

	// Copies a packet into out, at least as large, without the parameter sets before
	// its first slice that the configuration holds byte for byte: OBS's encoders
	// repeat them before every keyframe, and a decoder would parse each again, with
	// the allocations that takes. When one differs the packet is copied whole, since
	// the others refer to it.
	//
	// A decoder keeps a set that differs in place of the configuration's, through a
	// flush too, so from then on no set counts as known until the next assign().
	size_t copyWithout(std::span<const uint8_t> packet, std::span<uint8_t> out) noexcept;

	// True for an empty packet, and for an H.264 one without a slice or a new
	// parameter set: FFmpeg refuses both as damaged. It takes an HEVC one without a
	// slice.
	bool nothingToDecodeIn(std::span<const uint8_t> packet) const noexcept;

#ifdef TAPELOOP_COUNT_COMPARISONS
	size_t comparisons() const noexcept { return comparisons_; }
#endif

private:
	struct Set {
		size_t at = 0;
		size_t size = 0;
	};

	std::span<const uint8_t> bytesOf(Set set) const noexcept;
	bool holds(std::span<const uint8_t> nal) const noexcept;
	bool canDropSets(std::span<const uint8_t> packet, size_t length) noexcept;
#ifdef TAPELOOP_COUNT_COMPARISONS
	void countComparison() const noexcept { ++comparisons_; }
#else
	void countComparison() const noexcept {}
#endif

	VideoCodec codec_ = VideoCodec::H264;
	std::vector<uint8_t> config_;
	// Into config_, sorted by size and then by bytes.
	std::vector<Set> sets_;
#ifdef TAPELOOP_COUNT_COMPARISONS
	mutable size_t comparisons_ = 0;
#endif
};

// In a set cut short, FFmpeg's MP4 muxer reads counts of billions past its end and steps
// through each, for minutes. Data that is not Annex B passes: the muxer does not read the
// sets in it.
bool sequenceParameterSetsAreWhole(VideoCodec codec, std::span<const uint8_t> data) noexcept;

} // namespace tapeloop
