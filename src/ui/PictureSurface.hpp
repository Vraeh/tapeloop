// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

#include <cstdint>

namespace tapeloop::ui {

// Implemented on libobs; tests replace it, so the widget that shows it runs without OBS.
// UI thread only.
class PictureSurface {
public:
	PictureSurface() = default;
	virtual ~PictureSurface() = default;

	PictureSurface(const PictureSurface &) = delete;
	PictureSurface &operator=(const PictureSurface &) = delete;
	PictureSurface(PictureSurface &&) = delete;
	PictureSurface &operator=(PictureSurface &&) = delete;

	// The window is a native id as Qt's winId() gives it, and the size is in device
	// pixels.
	virtual bool attach(uintptr_t window, uint32_t width, uint32_t height) = 0;
	virtual void resize(uint32_t width, uint32_t height) = 0;
	// For a window now on another screen, or on one that changed between SDR and HDR.
	virtual void updateColorSpace() = 0;
	// Disabled, it draws nothing and costs nothing.
	virtual void setEnabled(bool enabled) = 0;
	// The window may go after this.
	virtual void detach() noexcept = 0;
};

} // namespace tapeloop::ui
