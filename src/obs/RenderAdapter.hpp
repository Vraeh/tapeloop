// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

#include <cstdint>
#include <optional>

namespace tapeloop::obs {

// Call inside the graphics context, on whichever thread entered it. Empty unless OBS
// renders with Direct3D 11.
std::optional<uint64_t> renderAdapterLuid() noexcept;

struct AdapterMemory {
	// In bytes. An integrated adapter counts here only what is set aside for it.
	uint64_t dedicated = 0;
	// Its textures are in system memory.
	bool integrated = false;
};

// Graphics thread, inside the graphics context. Empty unless OBS renders with Direct3D
// 11.
std::optional<AdapterMemory> renderAdapterMemory() noexcept;

// What is left of the budget Windows gives this process on the adapter OBS renders with.
// Where the adapter has no memory of its own, no more than what is free of system memory.
// Empty when it is not known, as on every other system. Enters the graphics context
// itself.
std::optional<uint64_t> videoMemoryRoom() noexcept;

} // namespace tapeloop::obs
