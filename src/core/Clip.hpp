// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

#include "core/Gop.hpp"
#include "core/MediaTime.hpp"

#include <cstddef>
#include <memory>
#include <span>
#include <vector>

namespace tapeloop {

struct FrameLocation {
	size_t gop = 0;
	size_t packet = 0;
};

// A cut of one source between two frames, both inclusive. It holds whole GOPs, because
// decoding has to start at a keyframe, and shares them, so it outlives the buffer it was
// cut from.
class Clip {
public:
	Clip() = default;

	// The GOPs must be in time order. Empty when no frame falls in [from, to].
	Clip(std::vector<std::shared_ptr<const Gop>> gops, Nanoseconds from, Nanoseconds to);

	bool empty() const noexcept { return gops_.empty(); }
	// Meaningless on an empty clip.
	Nanoseconds in() const noexcept { return in_; }
	Nanoseconds out() const noexcept { return out_; }
	std::span<const std::shared_ptr<const Gop>> gops() const noexcept { return gops_; }

	std::vector<Nanoseconds> frameTimes() const;

	// The last frame starting at or before t, clamped to [in, out]. {0, 0} for an
	// empty clip.
	FrameLocation locate(Nanoseconds t) const noexcept;

	// Includes the frames outside [in, out] that decoding needs.
	size_t byteSize() const noexcept;

private:
	std::vector<std::shared_ptr<const Gop>> gops_;
	Nanoseconds in_{0};
	Nanoseconds out_{0};
};

} // namespace tapeloop
