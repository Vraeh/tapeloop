// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

#include "core/SourceBuffer.hpp"

#include <obs.h>

#include <atomic>
#include <memory>
#include <mutex>

namespace tapeloop::obs {

// Shared by the capture and the output, since libobs can still call an output its capture
// had to leave.
struct CaptureTarget {
	// Held while a packet is stored, and to take the buffer away from a running
	// output.
	std::mutex mutex;
	// Null once the output was left; it then drops whatever comes.
	SourceBuffer *buffer = nullptr;
	// Once the encoder has initialized, so a start that fails before keeps what the
	// buffer held.
	bool clearOnStart = false;
	// Set on the encoder's thread; the output stops itself then.
	std::atomic<bool> failed{false};
	// The encoder reported the error, rather than a packet that could not be stored.
	std::atomic<bool> encoderFailed{false};
};

inline constexpr const char *kCaptureOutputId = "tapeloop_capture";

// For tests that register it with a stop of their own.
obs_output_info captureOutputInfo();
void registerCaptureOutput();

// Null when libobs refuses.
obs_output_t *createCaptureOutput(const char *name, std::shared_ptr<CaptureTarget> target);

// Gives an output that does not stop to libobs, with the caller's references. Nothing
// reaches the buffer after that. The view and the encoder go only when libobs destroys
// the output, which it does after the threads that use them have ended.
void leaveCaptureOutput(obs_output_t *output, obs_encoder_t *encoder, obs_view_t *view) noexcept;

} // namespace tapeloop::obs
