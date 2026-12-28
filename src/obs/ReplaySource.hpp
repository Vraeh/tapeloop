// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

#include "obs/GpuPictures.hpp"
#include "obs/RenderAdapter.hpp"
#include "obs/ReplayPlayer.hpp"

#include <obs.h>

#include <cstdint>
#include <memory>
#include <optional>

namespace tapeloop::obs {

// A source that plays clips through a ReplayPlayer of its own: OBS's ticks move the
// playhead by the time that passed, and the source draws the frame decoded for it at the
// size of that frame. It is the source of the player's audio too, which OBS mixes while the
// source is in a channel and at a volume of its own that nothing changes. Tapeloop creates
// its sources itself, as private ones, which OBS's mixer does not list, and the type is
// kept out of OBS's list of sources to add. Registered once, at module load.
inline constexpr const char *kReplaySourceId = "tapeloop_replay_player";

// Where a player keeps pictures on the GPU; null where nothing can.
using GpuPicturesFactory = std::unique_ptr<GpuPictures> (*)();
std::unique_ptr<GpuPictures> makeGpuPictures();

// The memory of a machine for its players, from what its render adapter tells, if it
// does, and its system memory in bytes, zero when that cannot be read. An adapter that
// does not tell counts as an integrated one: a quarter of system memory holds the default
// cache, which a wrong guess at the adapter's own memory might cut short. So does one with
// less memory than that cache, as a driver may not say that its adapter is integrated.
PlayerMemory playerMemory(const std::optional<AdapterMemory> &adapter, uint64_t system) noexcept;

// Every player of the type makes its decoders with a copy of decoders, and its GPU
// pictures with pictures, inside the graphics context. It keeps decoded frames in the
// memory given, or in this machine's. Without audioDecoders its replays are silent.
void registerReplaySource(ReplayPlayer::DecoderFactory decoders, std::optional<PlayerMemory> memory = std::nullopt,
			  GpuPicturesFactory pictures = makeGpuPictures,
			  ReplayPlayer::AudioDecoderFactory audioDecoders = {});

// Creates a private source of kReplaySourceId, its player started. Null when libobs
// refuses, or the player cannot be made or started.
obs_source_t *createReplaySource(const char *name);

// The player of a source of kReplaySourceId, valid while the source is; null for any
// other source. Its controls and load() may be called from any thread.
ReplayPlayer *replayPlayer(obs_source_t *source);

} // namespace tapeloop::obs
