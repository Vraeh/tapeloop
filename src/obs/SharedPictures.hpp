// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

#include "core/DecodeFallback.hpp"
#include "core/FailurePacer.hpp"
#include "decode/Picture.hpp"
#include "obs/GpuPictures.hpp"
#include "obs/PictureRenderer.hpp"

#include <obs.h>

#include <array>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>

namespace tapeloop::obs {

// Windows only. OBS makes two NV12 textures shared with a keyed mutex; the decoder's
// device, another one on the same adapter (renderAdapterLuid), copies each picture into
// the one not being drawn, and the drawing side switches to it at its next latch(). When
// the textures are made again for another size, the one on screen is set aside and drawn
// until a picture of the new size is taken. OBS holds it with its key, so the decoder
// cannot write it.
//
// publish() runs on the decoder's thread, everything else inside the graphics context, on
// whichever thread entered it. The context lets in one thread at a time, so those calls
// never overlap. After a device loss OBS makes the textures again with new handles, which
// publish() then opens; what they held is gone, and the generation says so.
class SharedPictures final : public GpuPictures {
public:
	SharedPictures() noexcept;
	~SharedPictures() override;

	SharedPictures(const SharedPictures &) = delete;
	SharedPictures &operator=(const SharedPictures &) = delete;
	SharedPictures(SharedPictures &&) = delete;
	SharedPictures &operator=(SharedPictures &&) = delete;

	// False on adapters without NV12 support, outside Direct3D 11, for an odd size,
	// or when the textures cannot be made.
	bool prepare(uint32_t width, uint32_t height) noexcept override;
	bool publish(const decode::Picture &picture, Tag tag) noexcept override;
	// Gives the texture that was on screen back to the decoder, or lets go of the one
	// set aside.
	std::optional<Tag> latch() noexcept override;
	bool draw(PictureRenderer &renderer, uint32_t width, uint32_t height) noexcept override;
	uint64_t generation() const noexcept override;
	// Known before the first prepare() where there are no shared NV12 textures, as
	// with OBS on OpenGL.
	DecodeFallback refusal() const noexcept override { return refusal_; }

private:
	struct Opened;
	struct SetAside {
		gs_texture_t *luma = nullptr;
		gs_texture_t *chroma = nullptr;
		decode::Picture colors;
		Tag tag;
	};

	static void releaseDevice(void *data) noexcept;
	static void rebuildDevice(void *device, void *data) noexcept;
	// keepDrawing sets the one on screen aside instead.
	void destroyTextures(bool keepDrawing) noexcept;
	void destroySetAside() noexcept;

	// Inside the graphics context only. There is none set aside while one of the two
	// is on screen.
	std::array<gs_texture_t *, 2> luma_{};
	std::array<gs_texture_t *, 2> chroma_{};
	SetAside setAside_;
	FailurePacer takeFailures_;
	FailurePacer giveFailures_;
	FailurePacer setUpFailures_;

	// Under mutex_, down to writing_. keys_ is the key each texture was last released
	// with.
	mutable std::mutex mutex_;
	std::array<uint32_t, 2> handles_{};
	std::array<uint64_t, 2> keys_{};
	std::array<decode::Picture, 2> colors_{};
	std::array<Tag, 2> tags_{};
	uint64_t generation_ = 0;
	uint32_t width_ = 0;
	uint32_t height_ = 0;
	int ready_ = -1;
	int drawing_ = -1;
	int writing_ = -1;

	// Decoder thread only: the textures as its device opened them.
	std::unique_ptr<Opened> opened_;

	// Inside the graphics context only.
	DecodeFallback refusal_ = DecodeFallback::None;
};

} // namespace tapeloop::obs
