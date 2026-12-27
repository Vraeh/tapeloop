// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

#include "core/Clip.hpp"
#include "core/MediaTime.hpp"
#include "core/SourceBuffer.hpp"

#include <functional>
#include <span>
#include <string>
#include <vector>

namespace tapeloop {

struct MomentClip {
	// The core does not interpret it.
	std::string sourceKey;
	Clip clip;
};

struct Moment {
	// The range asked for, which the clips may cover only in part.
	Nanoseconds start{0};
	Nanoseconds end{0};
	std::vector<MomentClip> clips;
};

// The buffer must outlive the call to cutMoment.
struct MomentSource {
	std::string sourceKey;
	std::reference_wrapper<const SourceBuffer> buffer;
};

struct MomentCut {
	Moment moment;
	std::vector<std::string> skipped;
};

// Cuts [anchor - preRoll, anchor] from every source, but never further back than its own
// window: older footage was only kept for decoding, or came before an outage.
MomentCut cutMoment(std::span<const MomentSource> sources, Nanoseconds anchor, Nanoseconds preRoll);

} // namespace tapeloop
