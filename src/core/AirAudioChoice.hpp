// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

#include "core/BufferSettings.hpp"

#include <optional>

namespace tapeloop {

// What the operator picked for the next replay put on air with its audio, for that one
// only. With nothing picked, the setting holds, whatever it is by then.
class AirAudioChoice {
public:
	void choose(AirAudioMode mode) noexcept { chosen_ = mode; }
	void forget() noexcept { chosen_.reset(); }
	AirAudioMode orElse(AirAudioMode usual) const noexcept { return chosen_.value_or(usual); }

private:
	std::optional<AirAudioMode> chosen_;
};

} // namespace tapeloop
