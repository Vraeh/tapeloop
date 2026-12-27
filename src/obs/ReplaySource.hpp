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

// Tapeloop creates its sources of this type itself, as private ones, and the type is kept
// out of OBS's list of sources to add.
inline constexpr const char *kReplaySourceId = "tapeloop_replay_player";

// Null where no picture can stay on the GPU.
using GpuPicturesFactory = std::unique_ptr<GpuPictures> (*)();
std::unique_ptr<GpuPictures> makeGpuPictures();

// system is in bytes, zero when it cannot be read. An adapter that does not tell its
// memory, or tells less than the default cache, counts as an integrated one: a driver may
// not say that its adapter is integrated, and a wrong guess might cut the cache short.
PlayerMemory playerMemory(const std::optional<AdapterMemory> &adapter, uint64_t system) noexcept;

// Every player of the type copies decoders and calls pictures, inside the graphics
// context. Without memory, this machine's is used.
void registerReplaySource(ReplayPlayer::DecoderFactory decoders, std::optional<PlayerMemory> memory = std::nullopt,
			  GpuPicturesFactory pictures = makeGpuPictures);

// Null when libobs refuses, or the player cannot be made or started.
obs_source_t *createReplaySource(const char *name);

// Valid while the source is; null for a source of another type. Its controls and load()
// may be called from any thread.
ReplayPlayer *replayPlayer(obs_source_t *source);

} // namespace tapeloop::obs
