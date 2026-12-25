// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

#include <cstdint>
#include <optional>

namespace tapeloop::obs {

// The LUID of the adapter OBS renders with, so that a decoder can sit on the same GPU and
// share textures with OBS. Call inside the graphics context, on whichever thread entered
// it. Empty unless OBS renders with Direct3D 11.
std::optional<uint64_t> renderAdapterLuid() noexcept;

struct AdapterMemory {
	// In bytes. An integrated adapter counts here only what is set aside for it.
	uint64_t dedicated = 0;
	// It keeps its textures in system memory.
	bool integrated = false;
};

// The memory of the adapter OBS renders with. Graphics thread, inside the graphics
// context. Empty unless OBS renders with Direct3D 11 and the adapter tells both.
std::optional<AdapterMemory> renderAdapterMemory() noexcept;

// The video memory OBS can still take, as Windows reports it for this process: what is left
// of its budget on the adapter OBS renders with, zero when it is over it. Where the adapter
// has no memory of its own that is system memory, so it is no more than what is free of it.
// Empty when it is not known, as on every other system. Enters the graphics context itself.
std::optional<uint64_t> videoMemoryRoom() noexcept;

} // namespace tapeloop::obs
