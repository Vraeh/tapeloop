// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "obs/SharedPictures.hpp"

#include <d3d11.h>
#include <dxgi.h>
#include <wrl/client.h>

#include <util/platform.h>

#include <atomic>
#include <cerrno>
#include <cstdio>
#include <new>
#include <optional>
#include <utility>

namespace tapeloop::obs {

using Microsoft::WRL::ComPtr;

namespace {

// A texture released with kFree is the decoder's to write; with kFilled, OBS's to show.
// OBS holds key 0 on a texture it has just made.
constexpr uint64_t kFree = 1;
constexpr uint64_t kFilled = 2;
// Nobody else holds a texture the decoder writes, so this only guards against a driver
// that never answers.
constexpr DWORD kCopyWaitMs = 100;

using Words = std::array<char, 32>;

Words hresultWords(HRESULT result) noexcept
{
	Words words{};
	if (result == static_cast<HRESULT>(WAIT_TIMEOUT)) {
		std::snprintf(words.data(), words.size(), "timed out");
	} else if (result == static_cast<HRESULT>(WAIT_ABANDONED)) {
		std::snprintf(words.data(), words.size(), "was abandoned");
	} else {
		std::snprintf(words.data(), words.size(), "failed with 0x%08lX", static_cast<unsigned long>(result));
	}
	return words;
}

// libobs gives only these two outcomes of a keyed mutex call that does not succeed.
const char *obsWords(int result) noexcept
{
	return result == ETIMEDOUT ? "timed out" : "failed";
}

void sayFailure(FailurePacer &pacer, const char *what, const char *outcome) noexcept
{
	const std::optional<uint64_t> unsaid = pacer.fail(Nanoseconds{static_cast<int64_t>(os_gettime_ns())});
	if (!unsaid) {
		return;
	}
	if (*unsaid == 0) {
		blog(LOG_WARNING, "[tapeloop] A replay picture could not be handed over on the GPU: %s %s", what,
		     outcome);
	} else {
		blog(LOG_WARNING,
		     "[tapeloop] A replay picture could not be handed over on the GPU: %s %s, as it did %llu "
		     "more times since this was last said",
		     what, outcome, static_cast<unsigned long long>(*unsaid));
	}
}

} // namespace

struct SharedPictures::Opened {
	ComPtr<ID3D11Device> device;
	std::array<ComPtr<ID3D11Texture2D>, 2> textures;
	std::array<ComPtr<IDXGIKeyedMutex>, 2> mutexes;
	uint64_t generation = 0;
	FailurePacer openFailures;
	FailurePacer takeFailures;
	FailurePacer giveFailures;
};

SharedPictures::SharedPictures() noexcept : opened_(new(std::nothrow) Opened)
{
	gs_device_loss callbacks = {};
	callbacks.device_loss_release = releaseDevice;
	callbacks.device_loss_rebuild = rebuildDevice;
	callbacks.data = this;
	gs_register_loss_callbacks(&callbacks);
	if (!gs_nv12_available()) {
		refusal_ = DecodeFallback::NoSharedTextures;
	}
}

SharedPictures::~SharedPictures()
{
	gs_unregister_loss_callbacks(this);
	destroyTextures(false);
	destroySetAside();
}

bool SharedPictures::prepare(uint32_t width, uint32_t height) noexcept
{
	if (!opened_) {
		refusal_ = DecodeFallback::TexturesFailed;
		return false;
	}
	if (width == 0 || height == 0 || (width & 1) != 0 || (height & 1) != 0) {
		if (std::exchange(refusal_, DecodeFallback::TexturesFailed) != DecodeFallback::TexturesFailed) {
			blog(LOG_WARNING,
			     "[tapeloop] Shared textures for replay pictures have only even sizes, not %ux%u, so the "
			     "pictures are copied through memory",
			     width, height);
		}
		return false;
	}
	if (!gs_nv12_available()) {
		refusal_ = DecodeFallback::NoSharedTextures;
		// The same for every replay, so said once.
		static std::atomic<bool> said{false};
		if (!said.exchange(true)) {
			blog(LOG_WARNING,
			     "[tapeloop] This graphics card or OBS's renderer gives no shared NV12 textures, so replay "
			     "pictures are copied through memory. Replays work, but this costs CPU time and memory "
			     "bandwidth: it is not the optimal path");
		}
		return false;
	}
	// Only calls inside the graphics context write the size, and they do not overlap, so
	// reading it here needs no lock.
	if (luma_[0] && width == width_ && height == height_) {
		refusal_ = DecodeFallback::None;
		return true;
	}
	destroyTextures(true);

	std::array<uint32_t, 2> handles{};
	for (size_t i = 0; i < luma_.size(); ++i) {
		// When it cannot make a real NV12 texture, libobs makes two separate ones, each
		// with a handle of its own; a real one is a single texture behind both planes.
		if (!gs_texture_create_nv12(&luma_[i], &chroma_[i], width, height, GS_SHARED_KM_TEX) ||
		    gs_texture_get_obj(luma_[i]) != gs_texture_get_obj(chroma_[i]) ||
		    (handles[i] = gs_texture_get_shared_handle(luma_[i])) == GS_INVALID_HANDLE) {
			destroyTextures(false);
			if (std::exchange(refusal_, DecodeFallback::TexturesFailed) != DecodeFallback::TexturesFailed) {
				blog(LOG_WARNING,
				     "[tapeloop] Shared NV12 textures for replay pictures could not be made, so "
				     "pictures are copied through memory until they can be");
			}
			return false;
		}
	}

	int released = 0;
	{
		std::lock_guard lock(mutex_);
		for (size_t i = 0; i < luma_.size(); ++i) {
			const int result = gs_texture_release_sync(luma_[i], kFree);
			released = released != 0 ? released : result;
			keys_[i] = kFree;
		}
		handles_ = handles;
		width_ = width;
		height_ = height;
		ready_ = -1;
		drawing_ = -1;
		++generation_;
	}
	if (released != 0) {
		sayFailure(setUpFailures_, "giving a new shared texture to the decoder", obsWords(released));
	}
	refusal_ = DecodeFallback::None;
	return true;
}

bool SharedPictures::publish(const decode::Picture &picture, Tag tag) noexcept
{
	if (!opened_ || !picture.texture) {
		return false;
	}

	int target = 0;
	uint32_t handle = 0;
	uint64_t key = 0;
	uint64_t generation = 0;
	{
		std::lock_guard lock(mutex_);
		if (handles_[0] == 0 || picture.width != width_ || picture.height != height_) {
			return false;
		}
		// The one not on screen. With neither there, the picture published last stays where
		// latch() finds it until this one is copied.
		target = drawing_ == 0 || (drawing_ < 0 && ready_ == 0) ? 1 : 0;
		// Otherwise a picture published but not shown yet is replaced by this one.
		if (ready_ == target) {
			ready_ = -1;
		}
		writing_ = target;
		handle = handles_[static_cast<size_t>(target)];
		key = keys_[static_cast<size_t>(target)];
		generation = generation_;
	}

	auto *source = static_cast<ID3D11Texture2D *>(picture.texture);
	ComPtr<ID3D11Device> device;
	source->GetDevice(&device);
	Opened &opened = *opened_;
	if (opened.generation != generation || opened.device != device) {
		opened.textures = {};
		opened.mutexes = {};
		opened.device = device;
		opened.generation = generation;
	}
	const auto slot = static_cast<size_t>(target);
	if (!opened.textures[slot]) {
		auto *shared = reinterpret_cast<HANDLE>(static_cast<uintptr_t>(handle));
		HRESULT result = device->OpenSharedResource(shared, IID_PPV_ARGS(&opened.textures[slot]));
		if (SUCCEEDED(result)) {
			result = opened.textures[slot].As(&opened.mutexes[slot]);
		}
		if (FAILED(result)) {
			opened.textures[slot].Reset();
			opened.mutexes[slot].Reset();
			sayFailure(opened.openFailures, "opening a shared texture", hresultWords(result).data());
		}
	}

	bool copied = false;
	if (opened.mutexes[slot]) {
		// AcquireSync also succeeds, in the HRESULT sense, with WAIT_TIMEOUT.
		const HRESULT acquired = opened.mutexes[slot]->AcquireSync(key, kCopyWaitMs);
		if (acquired == S_OK) {
			ComPtr<ID3D11DeviceContext> context;
			device->GetImmediateContext(&context);
			const D3D11_BOX box = {0, 0, 0, picture.width, picture.height, 1};
			context->CopySubresourceRegion(opened.textures[slot].Get(), 0, 0, 0, 0, source,
						       picture.subresource, &box);
			const HRESULT released = opened.mutexes[slot]->ReleaseSync(kFilled);
			if (FAILED(released)) {
				sayFailure(opened.giveFailures, "giving a copied picture to OBS",
					   hresultWords(released).data());
			}
			copied = true;
		} else {
			sayFailure(opened.takeFailures, "taking a shared texture to copy into",
				   hresultWords(acquired).data());
		}
	}

	std::lock_guard lock(mutex_);
	writing_ = -1;
	if (copied && generation == generation_) {
		keys_[slot] = kFilled;
		colors_[slot] = picture;
		tags_[slot] = tag;
		ready_ = target;
	}
	return copied && generation == generation_;
}

std::optional<GpuPictures::Tag> SharedPictures::latch() noexcept
{
	std::optional<Tag> shown;
	int taken = 0;
	int released = 0;
	{
		std::lock_guard lock(mutex_);
		if (ready_ >= 0 && ready_ != writing_ && ready_ != drawing_) {
			taken = gs_texture_acquire_sync(luma_[static_cast<size_t>(ready_)], kFilled, 0);
			if (taken == 0) {
				if (drawing_ >= 0) {
					released = gs_texture_release_sync(luma_[static_cast<size_t>(drawing_)], kFree);
					keys_[static_cast<size_t>(drawing_)] = kFree;
				}
				drawing_ = ready_;
				ready_ = -1;
			}
		}
		if (drawing_ >= 0) {
			shown = tags_[static_cast<size_t>(drawing_)];
		}
	}
	if (taken != 0) {
		sayFailure(takeFailures_, "taking a copied picture to draw", obsWords(taken));
	}
	if (released != 0) {
		sayFailure(giveFailures_, "giving a drawn texture back to the decoder", obsWords(released));
	}
	if (shown) {
		destroySetAside();
	} else if (setAside_.luma) {
		shown = setAside_.tag;
	}
	return shown;
}

bool SharedPictures::draw(PictureRenderer &renderer, uint32_t width, uint32_t height) noexcept
{
	decode::Picture colors;
	int shown = -1;
	{
		std::lock_guard lock(mutex_);
		shown = drawing_;
		if (shown >= 0) {
			colors = colors_[static_cast<size_t>(shown)];
		}
	}
	if (shown < 0) {
		return setAside_.luma &&
		       renderer.drawNv12(setAside_.luma, setAside_.chroma, setAside_.colors, width, height);
	}
	const auto slot = static_cast<size_t>(shown);
	return renderer.drawNv12(luma_[slot], chroma_[slot], colors, width, height);
}

uint64_t SharedPictures::generation() const noexcept
{
	std::lock_guard lock(mutex_);
	return generation_;
}

void SharedPictures::releaseDevice(void *data) noexcept
{
	// libobs calls this before it goes through its textures, so one can be destroyed here.
	auto &self = *static_cast<SharedPictures *>(data);
	self.destroySetAside();
	std::lock_guard lock(self.mutex_);
	self.handles_ = {};
	self.ready_ = -1;
	self.drawing_ = -1;
	++self.generation_;
}

void SharedPictures::rebuildDevice(void *, void *data) noexcept
{
	// OBS made the textures again, with new handles, and holds them with key 0.
	auto &self = *static_cast<SharedPictures *>(data);
	int released = 0;
	bool unshared = false;
	{
		std::lock_guard lock(self.mutex_);
		if (!self.luma_[0]) {
			return;
		}
		for (size_t i = 0; i < self.luma_.size(); ++i) {
			self.handles_[i] = gs_texture_get_shared_handle(self.luma_[i]);
			unshared = unshared || self.handles_[i] == GS_INVALID_HANDLE;
			const int result = gs_texture_release_sync(self.luma_[i], kFree);
			released = released != 0 ? released : result;
			self.keys_[i] = kFree;
		}
		++self.generation_;
	}
	if (unshared) {
		sayFailure(self.setUpFailures_, "sharing a rebuilt texture", "failed: OBS gave it no shared handle");
	}
	if (released != 0) {
		sayFailure(self.setUpFailures_, "giving a rebuilt shared texture to the decoder", obsWords(released));
	}
}

void SharedPictures::destroyTextures(bool keepDrawing) noexcept
{
	int kept = -1;
	{
		std::lock_guard lock(mutex_);
		if (keepDrawing && drawing_ >= 0) {
			kept = drawing_;
			setAside_.colors = colors_[static_cast<size_t>(kept)];
			setAside_.tag = tags_[static_cast<size_t>(kept)];
		}
		handles_ = {};
		width_ = 0;
		height_ = 0;
		ready_ = -1;
		drawing_ = -1;
		++generation_;
	}
	if (kept >= 0) {
		setAside_.luma = std::exchange(luma_[static_cast<size_t>(kept)], nullptr);
		setAside_.chroma = std::exchange(chroma_[static_cast<size_t>(kept)], nullptr);
	}
	for (size_t i = 0; i < luma_.size(); ++i) {
		if (luma_[i]) {
			gs_texture_destroy(luma_[i]);
		}
		if (chroma_[i]) {
			gs_texture_destroy(chroma_[i]);
		}
		luma_[i] = nullptr;
		chroma_[i] = nullptr;
	}
}

void SharedPictures::destroySetAside() noexcept
{
	if (!setAside_.luma) {
		return;
	}
	gs_texture_destroy(setAside_.luma);
	gs_texture_destroy(setAside_.chroma);
	setAside_ = {};
}

} // namespace tapeloop::obs
